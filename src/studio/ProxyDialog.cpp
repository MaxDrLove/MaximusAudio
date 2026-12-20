// Free-proxy fallback dialog, opened from the Settings dialog (not offered in the packaged build). Lets the user opt in to routing stream
// downloads through public proxies, refresh and health-test the public proxy lists, and clear the stored list.
// Everything runs on the UI thread except proxy::Refresh, which runs on a detached worker thread: the worker reports
// progress through a mutex-protected struct and is stopped through a net::Cancellation token, while a window timer on the
// UI thread polls the future and the progress. The pool itself (ProxyPool.h) owns persistence and the consent flag.
#include "ProxyDialog.h"

#include "DialogLook.h"
#include "ProxyPool.h"
#include "StudioPages.h"

#include <commctrl.h>

#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

namespace maximus_studio::pages {
namespace {

// Timer id and period (milliseconds) of the UI-thread poll that watches the refresh worker.
constexpr UINT_PTR kPollTimer = 1;
constexpr UINT kPollMs = 150;

// What the worker thread hands back through the future when the refresh ends (success, failure or cancellation).
struct RefreshOutcome {
    HRESULT status = E_FAIL;
    proxy::RefreshResult result;
};

// Per-dialog state, stored in DWLP_USER. progress is written by the worker thread and read by the UI thread, so it is
// guarded by progressMutex; every other member is only touched on the UI thread.
// closeWhenDone defers closing the dialog until a cancelled worker has actually finished.
struct ProxyView {
    HWND owner = nullptr;
    DialogLook look;
    std::unique_ptr<net::Cancellation> cancel;
    std::future<RefreshOutcome> pending;
    std::mutex progressMutex;
    proxy::RefreshProgress progress;
    bool busy = false;
    bool closeWhenDone = false;
};

ProxyView* ViewOf(HWND dlg) { return reinterpret_cast<ProxyView*>(GetWindowLongPtrW(dlg, DWLP_USER)); }

void SetStatus(HWND dlg, std::wstring_view text) {
    SetDlgItemTextW(dlg, IDC_PROXY_STATUS, std::wstring(text).c_str());
}

// Creates the four report columns; widths are percentages of the list client width and the last column takes the
// remainder (minus a few pixels so no horizontal scroll bar appears).
void SetupList(HWND dlg) {
    const HWND list = GetDlgItem(dlg, IDC_PROXY_LIST);
    ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    RECT client{};
    GetClientRect(list, &client);
    const int address = client.right * 42 / 100;
    const int country = client.right * 18 / 100;
    const int secure = client.right * 16 / 100;
    const struct { const wchar_t* title; int width; } columns[] = {
        {Tr(L"Address"), address}, {Tr(L"Country"), country}, {Tr(L"HTTPS"), secure}, {Tr(L"Delay"), client.right - address - country - secure - 4}};
    LVCOLUMNW column{};
    column.mask = LVCF_TEXT | LVCF_WIDTH;
    for (int i = 0; i < static_cast<int>(std::size(columns)); ++i) {
        column.pszText = const_cast<wchar_t*>(columns[i].title);
        column.cx = columns[i].width;
        ListView_InsertColumn(list, i, &column);
    }
}

// Rebuilds the list from the proxies that currently passed the health test and shows their count in the status line.
void FillList(HWND dlg) {
    const HWND list = GetDlgItem(dlg, IDC_PROXY_LIST);
    ListView_DeleteAllItems(list);
    const auto working = proxy::Working();
    for (size_t i = 0; i < working.size(); ++i) {
        const proxy::Proxy& entry = working[i];
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(i);
        item.pszText = const_cast<wchar_t*>(entry.address.c_str());
        if (ListView_InsertItem(list, &item) < 0) continue;
        const std::wstring delay = TrFormat(L"%lu ms", entry.latencyMs);
        ListView_SetItemText(list, static_cast<int>(i), 1, const_cast<wchar_t*>(entry.country.c_str()));
        ListView_SetItemText(list, static_cast<int>(i), 2, const_cast<wchar_t*>(entry.https ? Tr(L"Yes") : Tr(L"No")));
        ListView_SetItemText(list, static_cast<int>(i), 3, const_cast<wchar_t*>(delay.c_str()));
    }
    SetStatus(dlg, TrFormat(L"%u working proxies.", static_cast<unsigned>(working.size())));
}

// Syncs the controls with the pool and the busy flag: while a refresh runs the Refresh button turns into Cancel and
// everything that would change the pool or close the dialog is disabled.
void UpdateControls(HWND dlg, const ProxyView& view) {
    CheckDlgButton(dlg, IDC_PROXY_ENABLED, proxy::Enabled() ? BST_CHECKED : BST_UNCHECKED);
    EnableWindow(GetDlgItem(dlg, IDC_PROXY_ENABLED), !view.busy);
    EnableWindow(GetDlgItem(dlg, IDC_PROXY_CLEAR), !view.busy && proxy::Count() != 0);
    EnableWindow(GetDlgItem(dlg, IDCANCEL), !view.busy);
    SetDlgItemTextW(dlg, IDC_PROXY_REFRESH, view.busy ? Tr(L"Cancel") : Tr(L"Refresh and test"));
}

// Privacy warning shown before the fallback is switched on; defaults to No because a public proxy sees the traffic.
bool AskConsent(HWND dlg) {
    const std::wstring notice =
        Tr(L"A free proxy can see your IP address and the stream. It may be unreliable or malicious. Only the chosen stream and proxy-health checks are sent; no account, key, cookie or search is sent. Enable this fallback?");
    return ShowBox(dlg, notice, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
}

// Starts proxy::Refresh on a detached thread wrapped in a packaged_task, so the UI can poll the future instead of
// blocking. The progress callback runs on the worker and returns false once the user cancelled, which stops the run.
void StartRefresh(HWND dlg, ProxyView& view) {
    if (!proxy::Enabled()) {
        SetStatus(dlg, Tr(L"Enable the free-proxy option first."));
        return;
    }
    if (view.busy) return;
    view.cancel = std::make_unique<net::Cancellation>();
    view.busy = true;
    view.closeWhenDone = false;
    {
        std::lock_guard lock(view.progressMutex);
        view.progress = {};
    }
    try {
        proxy::RefreshOptions options;
        options.test.cancel = view.cancel.get();
        options.progress = [&view](const proxy::RefreshProgress& progress) {
            std::lock_guard lock(view.progressMutex);
            view.progress = progress;
            return !view.cancel->Cancelled();
        };
        std::packaged_task<RefreshOutcome()> task([options = std::move(options)]() mutable {
            RefreshOutcome outcome;
            outcome.status = proxy::Refresh(options, outcome.result);
            return outcome;
        });
        view.pending = task.get_future();
        std::thread([task = std::move(task)]() mutable { task(); }).detach();
    } catch (const std::system_error&) {
        view.busy = false;
        SetStatus(dlg, Tr(L"Could not start the proxy refresh."));
        UpdateControls(dlg, view);
        return;
    }
    SetTimer(dlg, kPollTimer, kPollMs, nullptr);
    SetStatus(dlg, Tr(L"Reading and testing public proxy lists…"));
    UpdateControls(dlg, view);
}

// Collects the finished worker result, refreshes the list and reports success, cancellation or failure. A cancel that
// was requested by closing the dialog ends the dialog here, once the worker no longer touches the view.
void FinishRefresh(HWND dlg, ProxyView& view) {
    KillTimer(dlg, kPollTimer);
    RefreshOutcome outcome;
    try {
        outcome = view.pending.get();
    } catch (const std::exception&) {
        outcome.status = E_FAIL;
    }
    view.busy = false;
    FillList(dlg);
    if (FAILED(outcome.status) && outcome.status != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        SetStatus(dlg, TrFormat(L"Proxy refresh failed (Windows error %lu).", outcome.status & 0xFFFF));
    } else if (outcome.result.cancelled || outcome.status == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        SetStatus(dlg, Tr(L"Proxy refresh cancelled."));
    } else {
        SetStatus(dlg, TrFormat(L"Tested %u; %u working; %u HTTPS-capable.",
                                static_cast<unsigned>(outcome.result.tested), static_cast<unsigned>(outcome.result.working),
                                static_cast<unsigned>(outcome.result.https)));
    }
    UpdateControls(dlg, view);
    if (view.closeWhenDone) EndDialog(dlg, IDCANCEL);
}

// Timer tick: copies the latest worker progress into the status line, then finishes once the future is ready
// (a zero wait is a non-blocking readiness check).
void Poll(HWND dlg, ProxyView& view) {
    {
        std::lock_guard lock(view.progressMutex);
        if (view.progress.candidates) {
            SetStatus(dlg, TrFormat(L"%ls: %u of %u tested; %u working.", view.progress.source.c_str(),
                                    static_cast<unsigned>(view.progress.tested), static_cast<unsigned>(view.progress.candidates),
                                    static_cast<unsigned>(view.progress.working)));
        }
    }
    if (view.pending.valid() && view.pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
        FinishRefresh(dlg, view);
}

// Dialog procedure. Closing (Esc, the close button or Cancel) while a refresh runs only requests cancellation and sets
// closeWhenDone; the dialog stays open until the worker has finished.
INT_PTR CALLBACK ProxyProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        auto* view = reinterpret_cast<ProxyView*>(lParam);
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        TranslateDialog(dlg);
        view->look.Attach(dlg);
        SetupList(dlg);
        FillList(dlg);
        UpdateControls(dlg, *view);
        return TRUE;
    }
    ProxyView* view = ViewOf(dlg);
    if (!view) return FALSE;
    if (view->look.Handle(dlg, message, wParam, lParam)) return TRUE;
    switch (message) {
    case WM_TIMER:
        if (wParam == kPollTimer && view->busy) Poll(dlg, *view);
        return TRUE;
    case WM_CLOSE:
        if (view->busy) {
            view->closeWhenDone = true;
            view->cancel->Cancel();
            SetStatus(dlg, Tr(L"Cancelling proxy refresh…"));
            return TRUE;
        }
        EndDialog(dlg, IDCANCEL);
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDCANCEL:
            if (view->busy) {
                view->closeWhenDone = true;
                view->cancel->Cancel();
                SetStatus(dlg, Tr(L"Cancelling proxy refresh…"));
            } else EndDialog(dlg, IDCANCEL);
            return TRUE;
        case IDC_PROXY_ENABLED:
            if (view->busy) return TRUE;
            if (IsDlgButtonChecked(dlg, IDC_PROXY_ENABLED) == BST_CHECKED) {
                if (!AskConsent(dlg)) {
                    CheckDlgButton(dlg, IDC_PROXY_ENABLED, BST_UNCHECKED);
                    return TRUE;
                }
                proxy::SetEnabled(true);
            } else proxy::SetEnabled(false);
            UpdateControls(dlg, *view);
            return TRUE;
        case IDC_PROXY_REFRESH:
            if (view->busy) {
                view->cancel->Cancel();
                SetStatus(dlg, Tr(L"Cancelling proxy refresh…"));
            } else StartRefresh(dlg, *view);
            return TRUE;
        case IDC_PROXY_CLEAR:
            if (view->busy) return TRUE;
            proxy::Clear();
            FillList(dlg);
            UpdateControls(dlg, *view);
            return TRUE;
        default:
            return FALSE;
        }
    default:
        return FALSE;
    }
}

} // namespace

// Runs the dialog modally; the owner is promoted to its root window because a dialog must be owned by a top-level window.
INT_PTR ShowProxies(HWND owner) {
    ProxyView view;
    view.owner = owner ? GetAncestor(owner, GA_ROOT) : nullptr;
    const INT_PTR result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_PROXIES), view.owner, ProxyProc,
                                           reinterpret_cast<LPARAM>(&view));
    if (result == -1) Report(view.owner, Tr(L"Opening proxy settings"), static_cast<LSTATUS>(GetLastError()));
    return result;
}

} // namespace maximus_studio::pages
