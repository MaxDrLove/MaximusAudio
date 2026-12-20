// Look and helpers shared by the modal dialogs of the studio. DialogLook gives a dialog the studio backdrop and, for
// dialogs without a header of their own, a brand band over the top. ShowBox is the studio's message box (built in
// code, so that it follows the language, DPI and theme of the studio), and RunTransfer shows a cancellable progress
// dialog around a blocking network job. All of it runs on the UI thread; only the transfer job itself runs on a worker.
#include "StudioPages.h"
#include "DialogLook.h"
#include "Network.h"

#include <algorithm>
#include <future>
#include <string>
#include <vector>

namespace maximus_studio::pages {
namespace {

constexpr UINT WM_APP_DIALOG_LOOK = WM_APP + 45; // posted after a change of DPI, theme or contrast: the look is rebuilt
constexpr int kHeaderUnits = 28;                 // height of the band, in dialog units

// A themed group box repaints the background under its title through the dialog, in a device context that starts at the
// box. The studio backdrop is one bitmap of the dialog, so its origin has to follow that context.
LRESULT CALLBACK AlignBackdrop(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR) {
    if (message == WM_NCDESTROY) RemoveWindowSubclass(dlg, AlignBackdrop, id);
    if (message == WM_ERASEBKGND) {
        const auto dc = reinterpret_cast<HDC>(wParam);
        if (const auto brush = reinterpret_cast<HBRUSH>(SendMessageW(dlg, WM_CTLCOLORDLG, wParam, reinterpret_cast<LPARAM>(dlg)))) {
            POINT shift{};
            GetViewportOrgEx(dc, &shift);
            SetBrushOrgEx(dc, shift.x, shift.y, nullptr);
            RECT client{};
            GetClientRect(dlg, &client);
            FillRect(dc, &client, brush);
            return TRUE;
        }
    }
    return DefSubclassProc(dlg, message, wParam, lParam);
}

// Converts a rectangle from dialog units (which depend on the dialog font and DPI) to client pixels.
RECT FromUnits(HWND dlg, int x, int y, int width, int height) {
    RECT r{x, y, x + width, y + height};
    MapDialogRect(dlg, &r);
    return r;
}

// Height in pixels of the brand band at the current DPI.
LONG BandHeight(HWND dlg) { return FromUnits(dlg, 0, 0, 0, kHeaderUnits).bottom; }

// Creates a visible child control with the font of the dialog (controls made in code do not inherit it).
HWND Child(HWND dlg, const wchar_t* type, const wchar_t* text, DWORD style, const RECT& r, int id) {
    const HWND child = CreateWindowExW(0, type, text, WS_CHILD | WS_VISIBLE | style, r.left, r.top, r.right - r.left, r.bottom - r.top, dlg,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    if (child) SendMessageW(child, WM_SETFONT, SendMessageW(dlg, WM_GETFONT, 0, 0), FALSE);
    return child;
}

// The monitor of the owner, or the one of the dialog when it has no visible owner.
void Center(HWND dlg) {
    const HWND owner = GetWindow(dlg, GW_OWNER);
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(MonitorFromWindow(owner && IsWindowVisible(owner) ? owner : dlg, MONITOR_DEFAULTTONEAREST), &info)) return;
    RECT frame{};
    GetWindowRect(dlg, &frame);
    const RECT& area = info.rcWork;
    const int x = area.left + ((area.right - area.left) - (frame.right - frame.left)) / 2;
    const int y = area.top + ((area.bottom - area.top) - (frame.bottom - frame.top)) / 2;
    SetWindowPos(dlg, nullptr, std::max<int>(area.left, x), std::max<int>(area.top, y), 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

} // namespace

// ---- Transfer dialog (RunTransfer) ----
namespace {
// State of one transfer dialog. It lives on the stack of RunTransfer. progress is shared with the worker: the worker
// publishes done and total (bytes) and polls the cancel token, the dialog reads them.
struct Transfer {
    const wchar_t* title;
    const std::function<HRESULT(net::TransferProgress&)>& work;
    DialogLook look;
    net::TransferProgress progress;
    std::future<HRESULT> pending;
    HRESULT result = E_FAIL;
};

// The job starts on a worker thread when the dialog opens, and a 100 ms timer (id 1) watches it. The bar is a marquee
// until the worker reports a total size, then shows done/total. Cancel, the close button and WM_DESTROY only request
// cancellation: the dialog stays until the job returns, so the worker never outlives the Transfer it uses.
INT_PTR CALLBACK TransferProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        auto& job = *reinterpret_cast<Transfer*>(lParam);
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        TranslateDialog(dlg);
        SetWindowTextW(dlg, job.title);
        job.look.Attach(dlg);
        SendDlgItemMessageW(dlg, IDC_TRANSFER_BAR, PBM_SETMARQUEE, TRUE, 35);
        if (!SetTimer(dlg, 1, 100, nullptr)) {
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        try {
            job.pending = std::async(std::launch::async, [&job] { return job.work(job.progress); });
        } catch (const std::system_error&) {
            job.result = HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES);
            EndDialog(dlg, IDCANCEL);
        }
        return TRUE;
    }
    auto* job = reinterpret_cast<Transfer*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (!job) return FALSE;
    if (job->look.Handle(dlg, message, wParam, lParam)) return TRUE;
    if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wParam) == IDCANCEL) || message == WM_DESTROY) {
        if (job->pending.valid()) {
            job->progress.cancel.Cancel();
            EnableWindow(GetDlgItem(dlg, IDCANCEL), FALSE);
        }
        return TRUE;
    }
    if (message != WM_TIMER || wParam != 1 || !job->pending.valid()) return FALSE;
    const auto total = job->progress.total.load();
    if (total) {
        const HWND bar = GetDlgItem(dlg, IDC_TRANSFER_BAR);
        const auto style = GetWindowLongPtrW(bar, GWL_STYLE);
        if (style & PBS_MARQUEE) {
            SendMessageW(bar, PBM_SETMARQUEE, FALSE, 0);
            SetWindowLongPtrW(bar, GWL_STYLE, style & ~PBS_MARQUEE);
        }
        SendMessageW(bar, PBM_SETPOS, job->progress.done.load() * 100 / total, 0);
    }
    if (job->pending.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
        KillTimer(dlg, 1);
        try {
            job->result = job->pending.get();
        } catch (const std::bad_alloc&) {
            job->result = E_OUTOFMEMORY;
        } catch (const std::system_error& error) {
            job->result = HRESULT_FROM_WIN32(error.code().value());
        }
        EndDialog(dlg, IDOK);
    }
    return TRUE;
}
}

// Runs `work` on a worker thread behind a modal progress dialog and returns its result, so the caller can stay
// synchronous. The dialog failing to open returns that Win32 error as an HRESULT; a cancelled job returns whatever
// the job reports. The caller must keep `work` valid until this returns (it is only referenced).
HRESULT RunTransfer(HWND owner, const wchar_t* title, const std::function<HRESULT(net::TransferProgress&)>& work) {
    Transfer job{title, work};
    const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_TRANSFER), owner,
                                        TransferProc, reinterpret_cast<LPARAM>(&job));
    if (result == -1) return HRESULT_FROM_WIN32(GetLastError());
    return job.result;
}

// ---- DialogLook ----
DialogLook::~DialogLook() {
    if (heading_) DeleteObject(heading_);
}

// Same heading as the studio window: the base dialog font at 16 pt, semibold.
void DialogLook::SetHeadingFont(HWND dlg) {
    LOGFONTW face{};
    const auto base = reinterpret_cast<HFONT>(SendMessageW(dlg, WM_GETFONT, 0, 0));
    if (!GetObjectW(base, sizeof(face), &face)) return;
    face.lfHeight = -MulDiv(16, static_cast<int>(GetDpiForWindow(dlg)), 72);
    face.lfWeight = FW_SEMIBOLD;
    HFONT font = CreateFontIndirectW(&face);
    if (!font) return;
    SendDlgItemMessageW(dlg, IDC_PAGE_TITLE, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    if (heading_) DeleteObject(heading_);
    heading_ = font;
}

// Adds the brand band at the top of a dialog that has no header of its own: the window grows by the band height, every
// existing control moves down by it, and an icon, the brand text and the title (the old caption) are created in the
// new space. Positions are in dialog units so the band scales with the font. The band is skipped (header_ = 0) when
// the screen has no room left for it.
void DialogLook::InjectHeader(HWND dlg) {
    RECT work{};
    MONITORINFO info{sizeof(info)};
    const HWND owner = GetWindow(dlg, GW_OWNER);
    if (GetMonitorInfoW(MonitorFromWindow(owner && IsWindowVisible(owner) ? owner : dlg, MONITOR_DEFAULTTONEAREST), &info)) work = info.rcWork;
    RECT frame{};
    GetWindowRect(dlg, &frame);
    // A dialog that already fills the screen keeps its size: the band takes what is left, and nothing if that is too little.
    const LONG room = work.bottom > work.top ? (work.bottom - work.top) - (frame.bottom - frame.top) : header_;
    header_ = std::min(header_, room);
    if (header_ < FromUnits(dlg, 0, 0, 0, 14).bottom) {
        header_ = 0;
        return;
    }
    std::vector<std::pair<HWND, POINT>> controls;
    for (HWND child = GetWindow(dlg, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        RECT r{};
        GetWindowRect(child, &r);
        POINT corner{r.left, r.top};
        ScreenToClient(dlg, &corner);
        controls.emplace_back(child, corner);
    }
    SetWindowPos(dlg, nullptr, 0, 0, frame.right - frame.left, frame.bottom - frame.top + header_, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    for (const auto& [child, corner] : controls)
        SetWindowPos(child, nullptr, corner.x, corner.y + header_, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

    RECT client{};
    GetClientRect(dlg, &client);
    const int units = static_cast<int>(client.right * 4 / std::max<LONG>(1, FromUnits(dlg, 0, 0, 4, 0).right)); // width in dialog units
    const int iconSize = FromUnits(dlg, 0, 0, 0, 20).bottom;
    const RECT iconBox = FromUnits(dlg, 10, 3, 20, 20);
    if (const HWND icon = Child(dlg, L"STATIC", nullptr, SS_ICON | SS_REALSIZECONTROL, iconBox, -1)) {
        const auto image = LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_MAXIMUS_AUDIO), IMAGE_ICON, iconSize, iconSize, LR_DEFAULTCOLOR | LR_SHARED);
        if (image) SendMessageW(icon, STM_SETICON, reinterpret_cast<WPARAM>(image), 0);
    }
    Child(dlg, L"STATIC", L"MAXIMUS AUDIO", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, FromUnits(dlg, 39, 1, units - 47, 9), IDC_BRAND);
    wchar_t caption[128]{};
    GetWindowTextW(dlg, caption, ARRAYSIZE(caption));
    Child(dlg, L"STATIC", caption, SS_LEFT | SS_CENTERIMAGE | SS_NOPREFIX | SS_ENDELLIPSIS, FromUnits(dlg, 38, 10, units - 46, 17), IDC_PAGE_TITLE);
    Center(dlg);
}

// Dialogs that already contain a title control draw their own header; the others get the injected band. Rounded
// corners are requested from DWM (Windows 11; ignored by older versions).
void DialogLook::Attach(HWND dlg) {
    const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    DwmSetWindowAttribute(dlg, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    const bool own = GetDlgItem(dlg, IDC_PAGE_TITLE) != nullptr;
    if (!own) {
        header_ = BandHeight(dlg);
        InjectHeader(dlg);
    }
    SetHeadingFont(dlg);
    look_.SetHeader(own ? 0 : header_);
    look_.Attach(dlg);
    SetWindowSubclass(dlg, AlignBackdrop, 2, 0); // after Attach: it must see the messages first
    look_.Refresh(dlg, L"");
}

void DialogLook::SetTitle(HWND dlg, const wchar_t* title) const { SetDlgItemTextW(dlg, IDC_PAGE_TITLE, title); }

bool DialogLook::Handle(HWND dlg, UINT message, WPARAM wParam, LPARAM) {
    switch (message) {
    case WM_DPICHANGED:
    case WM_SYSCOLORCHANGE:
    case WM_THEMECHANGED:
        PostMessageW(dlg, WM_APP_DIALOG_LOOK, 0, 0); // PerMonitorV2 dialogs resize their children first
        return false;
    case WM_SETTINGCHANGE:
        if (wParam == SPI_SETHIGHCONTRAST) PostMessageW(dlg, WM_APP_DIALOG_LOOK, 0, 0);
        return false;
    case WM_APP_DIALOG_LOOK:
        if (header_) {
            header_ = BandHeight(dlg);
            look_.SetHeader(header_);
        }
        SetHeadingFont(dlg);
        look_.Refresh(dlg, L"");
        return true;
    default:
        return false;
    }
}

// ---- Message box -------------------------------------------------------------------------------------------------------

namespace {

// One message box: its text, the MB_* flags and the ids of its buttons from left to right.
struct Box {
    std::wstring text;
    UINT type = MB_OK;
    DialogLook look;
    std::vector<int> buttons; // ids, in the order they are shown
};

// Buttons of an MB_* type in the order Windows shows them. Only the kinds listed in DialogLook.h are used by the studio.
std::vector<int> ButtonsFor(UINT type) {
    switch (type & MB_TYPEMASK) {
    case MB_OKCANCEL: return {IDOK, IDCANCEL};
    case MB_YESNO: return {IDYES, IDNO};
    case MB_YESNOCANCEL: return {IDYES, IDNO, IDCANCEL};
    case MB_ABORTRETRYIGNORE: return {IDABORT, IDRETRY, IDIGNORE};
    case MB_RETRYCANCEL: return {IDRETRY, IDCANCEL};
    case MB_CANCELTRYCONTINUE: return {IDCANCEL, IDTRYAGAIN, IDCONTINUE};
    default: return {IDOK};
    }
}

// Button labels come from the studio language, not from Windows (the system message box would use its own).
const wchar_t* ButtonText(int id) {
    switch (id) {
    case IDCANCEL: return Tr(L"Cancel");
    case IDYES: return Tr(L"Yes");
    case IDNO: return Tr(L"No");
    case IDRETRY: return Tr(L"Retry");
    case IDABORT: return Tr(L"Abort");
    case IDIGNORE: return Tr(L"Ignore");
    case IDTRYAGAIN: return Tr(L"Try again");
    case IDCONTINUE: return Tr(L"Continue");
    default: return Tr(L"OK");
    }
}

// Caption of the box from its icon kind; no icon gives the product title.
const wchar_t* KindTitle(UINT type) {
    switch (type & MB_ICONMASK) {
    case MB_ICONERROR: return Tr(L"Error");
    case MB_ICONWARNING: return Tr(L"Warning");
    case MB_ICONQUESTION: return Tr(L"Question");
    case MB_ICONINFORMATION: return Tr(L"Information");
    default: return kTitle;
    }
}

LPCWSTR KindIcon(UINT type) {
    switch (type & MB_ICONMASK) {
    case MB_ICONERROR: return IDI_ERROR;
    case MB_ICONWARNING: return IDI_WARNING;
    case MB_ICONQUESTION: return IDI_QUESTION;
    case MB_ICONINFORMATION: return IDI_INFORMATION;
    default: return nullptr;
    }
}

// The dialog is built when it opens: the template only gives it a frame and a font.
std::vector<WORD> BoxTemplate() {
    std::vector<WORD> data;
    const auto put = [&](DWORD value, bool wide) {
        data.push_back(static_cast<WORD>(value & 0xFFFF));
        if (wide) data.push_back(static_cast<WORD>(value >> 16));
    };
    put(DS_MODALFRAME | DS_SETFONT | WS_POPUP | WS_CAPTION | WS_SYSMENU, true);
    put(0, true);
    for (int i = 0; i < 5; ++i) put(0, false); // no control, x, y, cx, cy
    put(0, false);                              // no menu
    put(0, false);                              // default class
    for (const wchar_t c : std::wstring_view(kTitle)) put(c, false);
    put(0, false);
    // Point size and face of the dialog font (the DS_SETFONT part of the template).
    put(9, false);
    for (const wchar_t c : std::wstring_view(L"Segoe UI Variable Text")) put(c, false);
    put(0, false);
    return data;
}

// Lays the box out and creates its controls. Everything is measured in pixels scaled from 96 DPI. The text is measured
// with DrawText (word wrap, 240 to 440 wide) and the box is sized around it: icon and text side by side, then a
// right-aligned row of buttons, each at least 88 wide and as wide as its label needs. The default button comes
// from the MB_DEFBUTTON flag, limited to the buttons there are.
void BuildBox(HWND dlg, Box& box) {
    const UINT dpi = GetDpiForWindow(dlg);
    const auto px = [&](int value) { return MulDiv(value, static_cast<int>(dpi), 96); };
    const auto font = reinterpret_cast<HFONT>(SendMessageW(dlg, WM_GETFONT, 0, 0));
    const LPCWSTR iconName = KindIcon(box.type);
    const int icon = iconName ? px(32) : 0, gap = icon ? px(14) : 0, margin = px(20), buttonHeight = px(26);

    int textWidth = px(240), textHeight = px(44);
    std::vector<int> widths(box.buttons.size(), px(100));
    if (const HDC dc = GetDC(dlg)) {
        const HGDIOBJ previous = SelectObject(dc, font);
        RECT r{0, 0, px(440), 0};
        DrawTextW(dc, box.text.c_str(), static_cast<int>(box.text.size()), &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EXPANDTABS);
        textWidth = std::clamp<int>(r.right, px(240), px(440));
        textHeight = r.bottom;
        for (size_t i = 0; i < box.buttons.size(); ++i) {
            SIZE size{};
            const wchar_t* label = ButtonText(box.buttons[i]);
            GetTextExtentPoint32W(dc, label, static_cast<int>(wcslen(label)), &size);
            widths[i] = std::max<int>(px(88), size.cx + px(28));
        }
        SelectObject(dc, previous);
        ReleaseDC(dlg, dc);
    }
    int row = px(8) * (static_cast<int>(widths.size()) - 1);
    for (const int width : widths) row += width;
    const int content = icon + gap + textWidth;
    const int clientWidth = 2 * margin + std::max(content, row);
    const int body = std::max(textHeight, icon);
    const int clientHeight = px(18) + body + px(20) + buttonHeight + px(16);

    if (icon) {
        const RECT r{margin, px(18), margin + icon, px(18) + icon};
        if (const HWND image = Child(dlg, L"STATIC", nullptr, SS_ICON | SS_REALSIZECONTROL, r, -1)) {
            if (const auto handle = LoadImageW(nullptr, iconName, IMAGE_ICON, icon, icon, LR_SHARED)) SendMessageW(image, STM_SETICON, reinterpret_cast<WPARAM>(handle), 0);
        }
    }
    const RECT textBox{margin + icon + gap, px(18), margin + icon + gap + textWidth, px(18) + textHeight};
    Child(dlg, L"STATIC", box.text.c_str(), SS_LEFT | SS_NOPREFIX, textBox, -1);

    const int chosen = std::min<int>(static_cast<int>(box.buttons.size()) - 1, static_cast<int>((box.type & MB_DEFMASK) >> 8));
    int x = clientWidth - margin - row;
    const int y = px(18) + body + px(20);
    for (size_t i = 0; i < box.buttons.size(); ++i) {
        const RECT r{x, y, x + widths[i], y + buttonHeight};
        Child(dlg, L"BUTTON", ButtonText(box.buttons[i]), (static_cast<int>(i) == chosen ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON) | WS_TABSTOP, r, box.buttons[i]);
        x += widths[i] + px(8);
    }
    SendMessageW(dlg, DM_SETDEFID, static_cast<WPARAM>(box.buttons[static_cast<size_t>(chosen)]), 0);

// The frame is sized last: AdjustWindowRectExForDpi adds the caption and borders to the client size computed above.
    RECT frame{0, 0, clientWidth, clientHeight};
    AdjustWindowRectExForDpi(&frame, static_cast<DWORD>(GetWindowLongPtrW(dlg, GWL_STYLE)), FALSE,
                             static_cast<DWORD>(GetWindowLongPtrW(dlg, GWL_EXSTYLE)), dpi);
    SetWindowPos(dlg, nullptr, 0, 0, frame.right - frame.left, frame.bottom - frame.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    box.look.Attach(dlg);
    box.look.SetTitle(dlg, KindTitle(box.type));
    SetFocus(GetDlgItem(dlg, box.buttons[static_cast<size_t>(chosen)]));
}

// What Esc and the close button answer: Cancel when there is one, the only button of a plain OK box, nothing otherwise.
int Escape(const Box& box) {
    if (std::find(box.buttons.begin(), box.buttons.end(), IDCANCEL) != box.buttons.end()) return IDCANCEL;
    return box.buttons.size() == 1 ? box.buttons.front() : 0;
}

// The Box arrives through WM_INITDIALOG. The system alert sound of the icon kind plays when it opens, as with a normal
// message box. Only a button of the box ends the dialog.
INT_PTR CALLBACK BoxProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        auto& box = *reinterpret_cast<Box*>(lParam);
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        BuildBox(dlg, box);
        MessageBeep(box.type & MB_ICONMASK);
        return FALSE; // the focus is on the default button
    }
    auto* box = reinterpret_cast<Box*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (!box) return FALSE;
    if (box->look.Handle(dlg, message, wParam, lParam)) return TRUE;
    if (message == WM_CLOSE) {
        if (const int answer = Escape(*box)) EndDialog(dlg, answer);
        return TRUE;
    }
    if (message != WM_COMMAND || HIWORD(wParam) != BN_CLICKED) return FALSE;
    const int id = LOWORD(wParam);
    if (id == IDCANCEL) {
        if (const int answer = Escape(*box)) EndDialog(dlg, answer);
        return TRUE;
    }
    if (std::find(box->buttons.begin(), box->buttons.end(), id) == box->buttons.end()) return FALSE;
    EndDialog(dlg, id);
    return TRUE;
}

} // namespace

int ShowBox(HWND owner, std::wstring_view text, UINT type) {
    Box box;
    box.text.assign(text);
    box.type = type;
    box.buttons = ButtonsFor(type);
    const std::vector<WORD> shape = BoxTemplate();
    const HWND root = owner ? GetAncestor(owner, GA_ROOT) : nullptr;
    const INT_PTR result = DialogBoxIndirectParamW(GetModuleHandleW(nullptr), reinterpret_cast<const DLGTEMPLATE*>(shape.data()), root, BoxProc,
                                                   reinterpret_cast<LPARAM>(&box));
    if (result > 0) return static_cast<int>(result);
    const std::wstring plain(text);
    return MessageBoxW(root, plain.c_str(), kTitle, type); // the dialog could not be created: the system box still tells it
}

} // namespace maximus_studio::pages
