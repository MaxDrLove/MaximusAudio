// Auto EQ page of the studio: load or measure a frequency response, pick a target curve and a filter model, run the
// optimizer (AutoEq.h) and apply, export or reset the resulting parametric equalizer. The page draws its own response
// plot (a small window class, MaximusAudio.AutoEqPlot).
// Threading: everything is on the UI thread except the optimizer, which runs on one worker thread. The worker talks to
// the page only by posting WM_APP_AEQ_PROGRESS and WM_APP_AEQ_DONE (the result travels as a heap JobResult owned by the
// receiver) and polls an atomic cancel flag. Measurement itself is in AutoEqMeasurement.cpp / AutoEqDevices.cpp.
#include "StudioPages.h"
#include "AutoEq.h"
#include "AutoEqCatalog.h"
#include "AutoEqMeasurement.h"
#include "AutoEqWorkflow.h"
#include "Network.h"
#include "StudioLayout.h"
#include <commdlg.h>
#include <atomic>
#include <cmath>
#include <memory>
#include <thread>

namespace maximus_studio::pages {
namespace {

// Private window messages of the dialog, sent by the optimizer worker thread.
constexpr UINT WM_APP_AEQ_PROGRESS = WM_APP + 60;
constexpr UINT WM_APP_AEQ_DONE = WM_APP + 61;
// The plot covers 20 Hz to 20 kHz on a logarithmic frequency axis (natural logs of the limits).
const double kLogMin = std::log(20.0);
const double kLogMax = std::log(20000.0);

// Outcome of one optimizer run, allocated by the worker and handed to the UI thread inside WM_APP_AEQ_DONE.
struct JobResult {
    maximus_autoeq::Status status;
    maximus_autoeq::Result result;
};

// Everything the page owns, stored in DWLP_USER of the dialog. measurement is the response to correct and target the
// curve to reach (empty for Flat and House curve, which the optimizer builds itself). eq is the draft filter set shown
// in the list and plot, not yet applied to the engine; plotSettings holds the sample rate and target kind for drawing.
struct AutoEqView {
    maximus_autoeq::Curve measurement, target, fileTarget;
    std::vector<std::string_view> catalogTargets;
    int targetIndex = 0;
    MaximusParametricEq eq = maximus_peq::off;
    maximus_autoeq::Result result{};
    maximus_autoeq::Settings plotSettings{};
    std::shared_ptr<std::atomic_bool> cancel;
    std::thread worker;
    bool hasMeasurement = false;
    bool hasResult = false;
    bool busy = false;
};

AutoEqView* ViewOf(HWND dlg) { return reinterpret_cast<AutoEqView*>(GetWindowLongPtrW(dlg, DWLP_USER)); }

// Page status line; when the page is visible the text is also shown in the studio status line at the bottom (Notice).
void SetStatus(HWND dlg, std::wstring_view text) {
    SetDlgItemTextW(dlg, IDC_AEQ_STATUS, std::wstring(text).c_str());
    if (IsWindowVisible(dlg)) Notice(dlg, text);
}

// The file types of the dialogs, "description\0pattern\0...\0\0", with the descriptions in the user's language.
std::wstring FileFilter(std::initializer_list<std::pair<std::wstring, const wchar_t*>> types) {
    std::wstring filter;
    for (const auto& [description, pattern] : types) {
        filter += description;
        filter.push_back(L'\0');
        filter += pattern;
        filter.push_back(L'\0');
    }
    filter.push_back(L'\0');
    return filter;
}

// Common file dialog wrapper: returns the chosen path, false on cancel. The save variant asks before overwriting.
bool ChooseFile(HWND dlg, bool save, const wchar_t* filter, std::wstring& path) {
    std::wstring file(32768, L'\0'); // long paths too
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = dlg;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = file.data();
    ofn.nMaxFile = static_cast<DWORD>(file.size());
    ofn.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    if (!(save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn))) return false;
    path = file.c_str();
    return true;
}

void FillFilters(HWND dlg, const MaximusParametricEq& eq) {
    HWND list = GetDlgItem(dlg, IDC_AEQ_FILTERLIST);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (int i = 0; i < eq.count; ++i) {
        const std::wstring row = autoeq::FilterRow(eq.filter[i]);
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(row.c_str()));
    }
}

// Apply, Export and the Enable check box only make sense while there is a draft result (Export also needs a filter).
void EnableDraftActions(HWND dlg, const AutoEqView& view, bool enable = true) {
    EnableWindow(GetDlgItem(dlg, IDC_AEQ_APPLY), enable && view.hasResult);
    EnableWindow(GetDlgItem(dlg, IDC_AEQ_EXPORT), enable && view.hasResult && view.eq.count > 0);
    EnableWindow(GetDlgItem(dlg, IDC_AEQ_ENABLE), enable && view.hasResult);
}

// Makes `eq` the current draft: updates the check box, the filter list and the plot.
void SetEq(HWND dlg, AutoEqView& view, const MaximusParametricEq& eq) {
    view.eq = eq;
    view.hasResult = true;
    CheckDlgButton(dlg, IDC_AEQ_ENABLE, eq.enabled ? BST_CHECKED : BST_UNCHECKED);
    EnableDraftActions(dlg, view);
    FillFilters(dlg, eq);
    InvalidateRect(GetDlgItem(dlg, IDC_AEQ_PLOT), nullptr, TRUE);
}

// Drops the draft filters (not what is already applied to the engine). Called whenever an input that the result
// depended on changes, so a stale correction is never shown next to a new measurement or target.
void ClearDraft(HWND dlg, AutoEqView& view) {
    view.eq = maximus_peq::off;
    view.hasResult = false;
    FillFilters(dlg, view.eq);
    EnableDraftActions(dlg, view, false);
    CheckDlgButton(dlg, IDC_AEQ_ENABLE, BST_UNCHECKED);
    InvalidateRect(GetDlgItem(dlg, IDC_AEQ_PLOT), nullptr, TRUE);
}

// `rate` is the sampling rate (Hz) the optimizer should design for: the output mix rate of a live measurement, or the default for a file.
void LoadMeasurement(HWND dlg, AutoEqView& view, maximus_autoeq::Curve curve, double rate) {
    ClearDraft(dlg, view);
    view.measurement = std::move(curve);
    view.hasMeasurement = true;
    view.plotSettings.fs = rate;
    EnableWindow(GetDlgItem(dlg, IDC_AEQ_OPTIMIZE), TRUE);
}

// While the optimizer runs only Cancel is available; everything that could change its inputs is disabled.
void EnableInputs(HWND dlg, bool enable) {
    for (int id : {IDC_AEQ_DEVICES, IDC_AEQ_TEST_OUTPUT, IDC_AEQ_TEST_MIC, IDC_AEQ_TEST_RESPONSE, IDC_AEQ_HEADPHONES,
                   IDC_AEQ_TARGET, IDC_AEQ_FILES, IDC_AEQ_MODEL, IDC_AEQ_FILTERS, IDC_AEQ_RESET, IDC_AEQ_OPTIMIZE})
        EnableWindow(GetDlgItem(dlg, id), enable);
    EnableWindow(GetDlgItem(dlg, IDC_AEQ_CANCEL), !enable);
}

int SelectedOr(HWND dlg, int id, int fallback) {
    const int selected = Selected(dlg, id);
    return selected < 0 ? fallback : selected;
}

// Target combo box layout: 0 Flat, 1 House curve, 2 Custom curve (a file loaded by the user), then one entry per
// catalog target (names and data from the embedded IDR_AUTOEQ_TARGETS table). The first two map straight to the optimizer Target enum.
constexpr int kFileTarget = static_cast<int>(maximus_autoeq::Target::Custom);
constexpr int kFirstCatalogTarget = kFileTarget + 1;

// Applies a target choice. A catalog target is decoded only now (see AutoEqCatalog.h); on failure the combo box
// goes back to the previous choice. Catalog and file targets are both used as a Custom curve by the optimizer.
void SelectTarget(HWND dlg, AutoEqView& view, int index) {
    maximus_autoeq::Curve curve;
    if (index >= kFirstCatalogTarget) {
        const size_t item = static_cast<size_t>(index - kFirstCatalogTarget);
        if (item >= view.catalogTargets.size() ||
            !maximus_autoeq::ParseCurve(CatalogLines(view.catalogTargets[item]), curve)) {
            SendDlgItemMessageW(dlg, IDC_AEQ_TARGET, CB_SETCURSEL, view.targetIndex, 0);
            Report(dlg, Tr(L"Reading target curves"), ERROR_INVALID_DATA);
            return;
        }
    } else if (index == kFileTarget) curve = view.fileTarget;
    if (index != view.targetIndex) ClearDraft(dlg, view);
    view.target = std::move(curve);
    view.targetIndex = index;
    view.plotSettings.target = static_cast<maximus_autoeq::Target>(std::min(index, kFileTarget));
    if (!view.target.empty())
        SetStatus(dlg, TrFormat(L"Target curve loaded: %u points.", static_cast<unsigned>(view.target.hz.size())));
    else if (index == kFileTarget) SetStatus(dlg, Tr(L"Load a target curve before optimizing."));
    else SetStatus(dlg, L"");
    InvalidateRect(GetDlgItem(dlg, IDC_AEQ_PLOT), nullptr, TRUE);
}

// Starts the optimizer on a worker thread. The worker gets copies of the curves and settings, so the UI can keep
// changing its own state. Progress is posted as step/steps, and the result is posted once, even when cancelled.
void Optimize(HWND dlg, AutoEqView& view) {
    if (view.busy || !view.hasMeasurement) return;
    const maximus_autoeq::Settings settings =
        autoeq::MakeSettings(view.targetIndex, SelectedOr(dlg, IDC_AEQ_MODEL, 0), SelectedOr(dlg, IDC_AEQ_FILTERS, autoeq::kDefaultFiltersIndex),
                             view.plotSettings.fs);
    view.plotSettings = settings;
    if (settings.target == maximus_autoeq::Target::Custom && view.target.empty()) {
        SetStatus(dlg, autoeq::StatusText(maximus_autoeq::Status::NoCustomTarget, {}));
        return;
    }
    if (view.worker.joinable()) view.worker.join();
    view.cancel = std::make_shared<std::atomic_bool>(false);
    const auto cancel = view.cancel;
    const auto measurement = view.measurement;
    const auto target = view.target;
    view.busy = true;
    EnableInputs(dlg, false);
    EnableDraftActions(dlg, view, false);
    SendDlgItemMessageW(dlg, IDC_AEQ_PROGRESS, PBM_SETRANGE32, 0, settings.effort);
    SendDlgItemMessageW(dlg, IDC_AEQ_PROGRESS, PBM_SETPOS, 0, 0);
    SetStatus(dlg, Tr(L"Optimizing the measured response…"));
    view.worker = std::thread([dlg, cancel, measurement, target, settings] {
        auto* completed = new JobResult{};
        completed->status = maximus_autoeq::Optimize(
            measurement, settings.target == maximus_autoeq::Target::Custom ? &target : nullptr, settings, completed->result,
            [dlg, cancel](int step, int steps, double) {
                if (cancel->load(std::memory_order_relaxed)) return false;
                PostMessageW(dlg, WM_APP_AEQ_PROGRESS, static_cast<WPARAM>(step), static_cast<LPARAM>(steps));
                return true;
            });
        // Ownership of the result moves to the dialog with the message; if posting fails nobody else would free it.
        if (!PostMessageW(dlg, WM_APP_AEQ_DONE, 0, reinterpret_cast<LPARAM>(completed))) delete completed;
    });
}

// Loads a text file as the measurement or as the custom target (both are frequency / level tables, see ParseCurve).
void OpenCurve(HWND dlg, AutoEqView& view, bool target) {
    const std::wstring filter = FileFilter({{std::wstring(Tr(L"Frequency response")) + L" (*.txt;*.csv)", L"*.txt;*.csv"},
                                            {std::wstring(Tr(L"All files")) + L" (*.*)", L"*.*"}});
    std::wstring path;
    if (!ChooseFile(dlg, false, filter.c_str(), path)) return;
    std::string text;
    if (autoeq::ReadTextFile(path, text)) {
        SetStatus(dlg, Tr(L"Could not read the selected file."));
        return;
    }
    maximus_autoeq::Curve curve;
    maximus_autoeq::ParseReport report;
    if (!maximus_autoeq::ParseCurve(text, curve, &report)) {
        SetStatus(dlg, autoeq::StatusText(maximus_autoeq::Status::TooFewPoints, {}));
        return;
    }
    if (target) {
        ClearDraft(dlg, view);
        view.fileTarget = std::move(curve);
        SendDlgItemMessageW(dlg, IDC_AEQ_TARGET, CB_SETCURSEL, kFileTarget, 0);
        SelectTarget(dlg, view, kFileTarget);
    } else {
        LoadMeasurement(dlg, view, std::move(curve), maximus_autoeq::Settings{}.fs);
        SetStatus(dlg, TrFormat(L"Measurement loaded: %u points.", static_cast<unsigned>(report.points)));
    }
    InvalidateRect(GetDlgItem(dlg, IDC_AEQ_PLOT), nullptr, TRUE);
}

// Imports an Equalizer APO or AutoEQ text file as the draft filters, so existing corrections can be viewed and edited.
void ImportEq(HWND dlg, AutoEqView& view) {
    const std::wstring filter = FileFilter({{L"Equalizer APO / AutoEQ (*.txt;*.conf)", L"*.txt;*.conf"},
                                            {std::wstring(Tr(L"All files")) + L" (*.*)", L"*.*"}});
    std::wstring path;
    if (!ChooseFile(dlg, false, filter.c_str(), path)) return;
    std::string text;
    if (autoeq::ReadTextFile(path, text)) {
        SetStatus(dlg, Tr(L"Could not read the selected file."));
        return;
    }
    MaximusParametricEq eq{};
    maximus_autoeq::ImportReport report;
    if (!maximus_autoeq::ImportEqualizerApo(text, eq, &report)) {
        SetStatus(dlg, Tr(L"No supported equalizer filters were found."));
        return;
    }
    SetEq(dlg, view, eq);
    SetStatus(dlg, TrFormat(L"Imported %d filters; ignored %d lines.", report.filters, report.ignored));
}

// Pop-up menu under the Import button: measurement, target curve or filters. Menu allocation failures are reported.
void ChooseImport(HWND dlg, AutoEqView& view) {
    enum : UINT { Measurement = 1, Target, Filters };
    const HMENU menu = CreatePopupMenu();
    if (!menu || !AppendMenuW(menu, MF_STRING, Measurement, Tr(L"Load measurement…")) ||
        !AppendMenuW(menu, MF_STRING, Target, Tr(L"Load target…")) ||
        !AppendMenuW(menu, MF_STRING, Filters, Tr(L"Import filters…"))) {
        const auto error = GetLastError();
        if (menu) DestroyMenu(menu);
        Report(dlg, Tr(L"Import…"), error);
        return;
    }
    RECT button{};
    GetWindowRect(GetDlgItem(dlg, IDC_AEQ_FILES), &button);
    const UINT choice = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN,
                                         button.left, button.bottom, dlg, nullptr);
    DestroyMenu(menu);
    if (choice == Measurement || choice == Target) OpenCurve(dlg, view, choice == Target);
    else if (choice == Filters) ImportEq(dlg, view);
}

// Saves the draft filters as an Equalizer APO file (text, readable by other tools).
void ExportEq(HWND dlg, const AutoEqView& view) {
    const std::wstring filter = FileFilter({{L"Equalizer APO (*.txt;*.conf)", L"*.txt;*.conf"},
                                            {std::wstring(Tr(L"All files")) + L" (*.*)", L"*.*"}});
    std::wstring path;
    if (!ChooseFile(dlg, true, filter.c_str(), path)) return;
    if (autoeq::WriteTextFile(path, maximus_autoeq::ExportEqualizerApo(view.eq))) SetStatus(dlg, Tr(L"Could not write the selected file."));
    else SetStatus(dlg, Tr(L"Equalizer APO filters exported."));
}

// ---- Response plot ----
// Curve kinds: 0 measurement, 1 target, 2 measurement after the draft equalizer. One colour per kind.
COLORREF CurveColor(int index) {
    const COLORREF colors[] = {RGB(83, 171, 250), RGB(246, 190, 75), RGB(117, 220, 159)};
    return colors[index];
}

// Draws one curve into the plot rectangle. X is logarithmic (kLogMin..kLogMax). Y covers +12 dB (top) to -24 dB
// (bottom), values outside are clamped; levelOffset (the measurement mean) is subtracted so all curves are
// compared by shape rather than by absolute level. Kind 1 ignores the curve levels and plots the target at each frequency.
void DrawCurve(HDC dc, const RECT& plot, const maximus_autoeq::Curve& curve, const AutoEqView& view, int kind, double levelOffset) {
    if (curve.hz.size() < 2) return;
    const int width = plot.right - plot.left;
    const int height = plot.bottom - plot.top;
    std::vector<POINT> points;
    points.reserve(curve.hz.size());
    for (size_t i = 0; i < curve.hz.size(); ++i) {
        const double hz = curve.hz[i];
        const double x = (std::log(hz) - kLogMin) / (kLogMax - kLogMin);
        double db = curve.db[i] - levelOffset;
        if (kind == 1)
            db = maximus_autoeq::TargetDb(view.plotSettings,
                                          view.plotSettings.target == maximus_autoeq::Target::Custom ? &view.target : nullptr, hz);
        if (kind == 2) db += maximus_peq::response_db(view.eq, hz, view.plotSettings.fs);
        const double y = (12.0 - std::clamp(db, -24.0, 12.0)) / 36.0;
        points.push_back({plot.left + static_cast<LONG>(x * width), plot.top + static_cast<LONG>(y * height)});
    }
    HPEN pen = CreatePen(PS_SOLID, kind == 2 ? 2 : 1, CurveColor(kind));
    HGDIOBJ old = SelectObject(dc, pen);
    Polyline(dc, points.data(), static_cast<int>(points.size()));
    SelectObject(dc, old);
    DeleteObject(pen);
}

// Paint procedure of the plot control: grid (4 by 4 cells), axis labels, then the measurement, the target and the corrected curve.
LRESULT CALLBACK PlotProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message != WM_PAINT) return DefWindowProcW(window, message, wParam, lParam);
    PAINTSTRUCT paint{};
    HDC dc = BeginPaint(window, &paint);
    RECT client{};
    GetClientRect(window, &client);
    FillRect(dc, &client, GetSysColorBrush(COLOR_WINDOW));
    const RECT plot{client.left + 34, client.top + 10, client.right - 8, client.bottom - 22};
    HPEN grid = CreatePen(PS_SOLID, 1, GetSysColor(COLOR_3DSHADOW));
    HGDIOBJ old = SelectObject(dc, grid);
    for (int i = 0; i <= 4; ++i) {
        const int y = plot.top + MulDiv(plot.bottom - plot.top, i, 4);
        MoveToEx(dc, plot.left, y, nullptr);
        LineTo(dc, plot.right, y);
    }
    for (int i = 0; i <= 4; ++i) {
        const int x = plot.left + MulDiv(plot.right - plot.left, i, 4);
        MoveToEx(dc, x, plot.top, nullptr);
        LineTo(dc, x, plot.bottom);
    }
    SelectObject(dc, old);
    DeleteObject(grid);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
    TextOutW(dc, client.left + 2, plot.top, L"+12", 3);
    TextOutW(dc, client.left + 2, plot.top + (plot.bottom - plot.top) / 2, L"-6", 2);
    TextOutW(dc, client.left + 2, plot.bottom - 10, L"-24", 3);
    const auto* view = ViewOf(GetParent(window));
    if (view) {
        // With no measurement the target alone is drawn, centred on its own mean.
        const auto& base = view->hasMeasurement ? view->measurement : view->target;
        double mean = 0.0;
        for (double db : base.db) mean += db;
        if (!base.db.empty()) mean /= static_cast<double>(base.db.size());
        if (view->hasMeasurement) DrawCurve(dc, plot, view->measurement, *view, 0, mean);
        if (!view->target.empty() || (view->hasMeasurement && view->plotSettings.target == maximus_autoeq::Target::HouseCurve))
            DrawCurve(dc, plot,
                      !view->target.empty() ? view->target : base,
                      *view, 1, mean);
        if (view->hasMeasurement && view->hasResult) DrawCurve(dc, plot, view->measurement, *view, 2, mean);
    }
    EndPaint(window, &paint);
    return 0;
}

} // namespace

// Registers the plot window class; already registered counts as success.
bool RegisterAutoEqClass(HINSTANCE instance) {
    WNDCLASSEXW cls{sizeof(cls)};
    cls.lpfnWndProc = PlotProc;
    cls.hInstance = instance;
    cls.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    cls.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    cls.lpszClassName = L"MaximusAudio.AutoEqPlot";
    return RegisterClassExW(&cls) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

// Dialog procedure of the page. WM_DESTROY cancels and joins the worker and frees any result still queued, so no
// thread outlives the window and no JobResult leaks.
INT_PTR CALLBACK AutoEqProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_INITDIALOG: {
        auto view = std::make_unique<AutoEqView>();
        const wchar_t* targets[] = {TrNoop(L"Flat"), TrNoop(L"House curve"), TrNoop(L"Custom curve")};
        const wchar_t* models[] = {TrNoop(L"Peaking filters"), TrNoop(L"High-pass + peaking"),
                                   TrNoop(L"High-pass + peaking + low-pass"), TrNoop(L"Shelves + peaking")};
        for (const wchar_t* label : targets) AddItem(dlg, IDC_AEQ_TARGET, Tr(label));
        const LSTATUS catalogStatus = ReadAutoEqRows(IDR_AUTOEQ_TARGETS, [&](std::string_view name, std::string_view rows) {
            const auto label = net::Utf8ToWide(name);
            if (label.empty() || SendDlgItemMessageW(dlg, IDC_AEQ_TARGET, CB_ADDSTRING, 0,
                                                      reinterpret_cast<LPARAM>(label.c_str())) < 0) return false;
            view->catalogTargets.push_back(rows);
            return true;
        });
        if (catalogStatus) Report(dlg, Tr(L"Reading target curves"), catalogStatus);
        // 320 dialog units: catalog target names are long, so the drop-down list is wider than the combo box.
        RECT drop{0, 0, 320, 0};
        MapDialogRect(dlg, &drop);
        SendDlgItemMessageW(dlg, IDC_AEQ_TARGET, CB_SETDROPPEDWIDTH, drop.right, 0);
        for (const wchar_t* label : models) AddItem(dlg, IDC_AEQ_MODEL, Tr(label));
        for (int count = autoeq::kMinFilters; count < autoeq::kMinFilters + autoeq::kFilterChoices; ++count) {
            const std::wstring label = std::to_wstring(count);
            AddItem(dlg, IDC_AEQ_FILTERS, label.c_str());
        }
        SendDlgItemMessageW(dlg, IDC_AEQ_TARGET, CB_SETCURSEL, 0, 0);
        SendDlgItemMessageW(dlg, IDC_AEQ_MODEL, CB_SETCURSEL, 0, 0);
        SendDlgItemMessageW(dlg, IDC_AEQ_FILTERS, CB_SETCURSEL, autoeq::kDefaultFiltersIndex, 0);
        EnableWindow(GetDlgItem(dlg, IDC_AEQ_OPTIMIZE), FALSE);
        EnableWindow(GetDlgItem(dlg, IDC_AEQ_CANCEL), FALSE);
        EnableWindow(GetDlgItem(dlg, IDC_AEQ_ENABLE), FALSE);
        EnableWindow(GetDlgItem(dlg, IDC_AEQ_APPLY), FALSE);
        EnableWindow(GetDlgItem(dlg, IDC_AEQ_EXPORT), FALSE);
        // Show the correction that is currently saved, so the page starts from what the engine is using.
        MaximusParametricEq saved{};
        const LSTATUS status = ReadParametricEq(saved);
        if (status == ERROR_SUCCESS && (saved.count || saved.preamp_tenths || saved.enabled)) SetEq(dlg, *view, saved);
        else if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) Report(dlg, Tr(L"Reading Auto EQ"), status);
        SetWindowLongPtrW(dlg, DWLP_USER, reinterpret_cast<LONG_PTR>(view.release()));
        layout::Install(dlg, IDD_AUTOEQ);
        return TRUE;
    }
    case WM_DESTROY:
        if (auto* view = ViewOf(dlg)) {
            if (view->cancel) view->cancel->store(true, std::memory_order_relaxed);
            if (view->worker.joinable()) view->worker.join();
            MSG queued{};
            while (PeekMessageW(&queued, dlg, WM_APP_AEQ_DONE, WM_APP_AEQ_DONE, PM_REMOVE))
                delete reinterpret_cast<JobResult*>(queued.lParam);
            delete view;
        }
        SetWindowLongPtrW(dlg, DWLP_USER, 0);
        return FALSE;
    case WM_APP_AEQ_PROGRESS:
        SendDlgItemMessageW(dlg, IDC_AEQ_PROGRESS, PBM_SETPOS, wParam, 0);
        return TRUE;
    case WM_APP_AEQ_DONE: {
        std::unique_ptr<JobResult> completed(reinterpret_cast<JobResult*>(lParam));
        auto* view = ViewOf(dlg);
        if (!view) return TRUE;
        if (view->worker.joinable()) view->worker.join();
        view->busy = false;
        EnableInputs(dlg, true);
        if (completed->status == maximus_autoeq::Status::Ok) {
            view->result = completed->result;
            SetEq(dlg, *view, completed->result.eq);
        } else if (completed->status == maximus_autoeq::Status::NoCorrection) {
            view->result = completed->result;
            ClearDraft(dlg, *view);
        } else {
            EnableDraftActions(dlg, *view);
        }
        SetStatus(dlg, autoeq::StatusText(completed->status, completed->result));
        return TRUE;
    }
    case WM_COMMAND:
        break;
    default:
        return FALSE;
    }
    const int id = LOWORD(wParam);
    auto* view = ViewOf(dlg);
    if (!view) return FALSE;
    // While the optimizer runs, every command except Cancel is ignored.
    if (view->busy && id != IDC_AEQ_CANCEL) return TRUE;
    if (id == IDC_AEQ_DEVICES && HIWORD(wParam) == BN_CLICKED) {
        measurement::Device device;
        std::wstring name;
        if (measurement::ChooseDevice(dlg, view->measurement, static_cast<DWORD>(view->plotSettings.fs), device, name)) {
            LoadMeasurement(dlg, *view, std::move(device.response), device.rate);
            SetStatus(dlg, TrFormat(L"%ls: %.0f to %.0f Hz at %lu Hz. Choose a target and optimize.", name.c_str(),
                                    view->measurement.hz.front(), view->measurement.hz.back(), device.rate));
        }
    } else if (id == IDC_AEQ_TARGET && HIWORD(wParam) == CBN_SELCHANGE) {
        const int index = Selected(dlg, id);
        if (index != CB_ERR) SelectTarget(dlg, *view, index);
    } else if ((id == IDC_AEQ_MODEL || id == IDC_AEQ_FILTERS) && HIWORD(wParam) == CBN_SELCHANGE) {
        ClearDraft(dlg, *view);
        SetStatus(dlg, L"");
    } else if ((id == IDC_AEQ_TEST_OUTPUT || id == IDC_AEQ_TEST_MIC || id == IDC_AEQ_TEST_RESPONSE) && HIWORD(wParam) == BN_CLICKED) {
        const auto test = id == IDC_AEQ_TEST_OUTPUT ? measurement::Test::Output :
                          id == IDC_AEQ_TEST_MIC ? measurement::Test::Microphone : measurement::Test::Response;
        measurement::Device device;
        if (measurement::ShowTest(dlg, test, device)) {
            LoadMeasurement(dlg, *view, std::move(device.response), device.rate);
            SetStatus(dlg, TrFormat(L"Measurement loaded: %u points.", static_cast<unsigned>(view->measurement.hz.size())));
        }
    } else if (id == IDC_AEQ_FILES && HIWORD(wParam) == BN_CLICKED) ChooseImport(dlg, *view);
    else if (id == IDC_AEQ_HEADPHONES && HIWORD(wParam) == BN_CLICKED && !view->busy) {
        MaximusParametricEq eq{};
        std::wstring notice;
        if (ChooseHeadphonePreset(dlg, eq, notice)) {
            SetEq(dlg, *view, eq);
            SetStatus(dlg, notice);
        }
    }
    else if (id == IDC_AEQ_OPTIMIZE && HIWORD(wParam) == BN_CLICKED) Optimize(dlg, *view);
    else if (id == IDC_AEQ_CANCEL && HIWORD(wParam) == BN_CLICKED) {
        if (view->cancel) view->cancel->store(true, std::memory_order_relaxed);
    } else if (id == IDC_AEQ_ENABLE && HIWORD(wParam) == BN_CLICKED && view->hasResult) {
        view->eq.enabled = IsDlgButtonChecked(dlg, IDC_AEQ_ENABLE) == BST_CHECKED ? 1 : 0;
        InvalidateRect(GetDlgItem(dlg, IDC_AEQ_PLOT), nullptr, TRUE);
    } else if (id == IDC_AEQ_APPLY && HIWORD(wParam) == BN_CLICKED && view->hasResult) {
        view->eq.enabled = IsDlgButtonChecked(dlg, IDC_AEQ_ENABLE) == BST_CHECKED ? 1 : 0;
        const LSTATUS status = WriteParametricEq(view->eq);
        if (status == ERROR_SUCCESS) SetStatus(dlg, Tr(L"Auto EQ correction applied."));
        else Report(dlg, Tr(L"Applying Auto EQ"), status);
    } else if (id == IDC_AEQ_EXPORT && HIWORD(wParam) == BN_CLICKED && view->hasResult) ExportEq(dlg, *view);
    else if (id == IDC_AEQ_RESET && HIWORD(wParam) == BN_CLICKED) {
        ClearDraft(dlg, *view);
        const LSTATUS status = WriteParametricEq(maximus_peq::off);
        if (status == ERROR_SUCCESS) SetStatus(dlg, Tr(L"Auto EQ correction reset."));
        else Report(dlg, Tr(L"Resetting Auto EQ"), status);
        InvalidateRect(GetDlgItem(dlg, IDC_AEQ_PLOT), nullptr, TRUE);
    } else return FALSE;
    return TRUE;
}

} // namespace maximus_studio::pages
