// The Output options dialog, opened from the link on the Effects tab: stereo balance, loudness, mono and channel swap
// switches, and the true-peak limiter ceiling. It runs on the UI thread. Changes are written to the stored output
// options (ReadOutputOptions / WriteOutputOptions) shortly after each edit so the effect picks them up while the user
// listens; Cancel writes the values the dialog opened with back.
#include "OutputOptionsDialog.h"

#include "DialogLook.h"
#include "StudioPages.h"

#include <cstdlib>

namespace maximus_studio::pages {
namespace {

constexpr UINT_PTR kStoreTimer = 1;
constexpr UINT kStoreDelayMs = 120; // a drag of a slider stores once it pauses, not at every step

// Dialog state kept in DWLP_USER. storeStatus keeps the last failed write so that OK can report it instead of closing.
struct OutputView {
    DialogLook look;
    MaximusOutputOptions opened = maximus_output::defaults; // what the dialog opened with: Cancel puts it back
    MaximusOutputOptions stored = maximus_output::defaults; // what was stored last
    LSTATUS storeStatus = ERROR_SUCCESS;
};

OutputView* ViewOf(HWND dlg) { return reinterpret_cast<OutputView*>(GetWindowLongPtrW(dlg, DWLP_USER)); }

// Compares the raw bit patterns of the two option sets, so every field counts, including any added later.
bool Same(const MaximusOutputOptions& a, const MaximusOutputOptions& b) {
    return maximus_eq::words(a) == maximus_eq::words(b);
}

// Balance runs from -100 (fully left) to +100 (fully right) percent; 0 is the centre.
std::wstring BalanceText(int balance) {
    if (balance == 0) return Tr(L"Center");
    return balance > 0 ? TrFormat(L"Right %d%%", balance) : TrFormat(L"Left %d%%", -balance);
}

// The ceiling is stored in tenths of a dB below full scale (-120..-1, that is -12.0 to -0.1 dBTP), so it is shown with a
// real minus sign and the locale decimal separator.
std::wstring CeilingText(int tenths) {
    wchar_t text[24]{};
    swprintf_s(text, L"\u2212%d%lc%d dBTP", std::abs(tenths) / 10, DecimalPoint(), std::abs(tenths) % 10);
    return text;
}

// Updates the three value labels next to the sliders from the current slider positions.
void ShowValues(HWND dlg) {
    SetDlgItemTextW(dlg, IDC_OUT_BALANCE_VALUE, BalanceText(SliderPos(dlg, IDC_OUT_BALANCE)).c_str());
    SetDlgItemTextW(dlg, IDC_OUT_LOUDNESS_VALUE, TrFormat(L"%d%%", SliderPos(dlg, IDC_OUT_LOUDNESS)).c_str());
    SetDlgItemTextW(dlg, IDC_OUT_CEILING_VALUE, CeilingText(SliderPos(dlg, IDC_OUT_CEILING)).c_str());
}

// Puts a set of options into the controls (used on open and by the reset button).
void Show(HWND dlg, const MaximusOutputOptions& options) {
    SendDlgItemMessageW(dlg, IDC_OUT_BALANCE, TBM_SETPOS, TRUE, options.balance);
    SendDlgItemMessageW(dlg, IDC_OUT_LOUDNESS, TBM_SETPOS, TRUE, options.loudness);
    SendDlgItemMessageW(dlg, IDC_OUT_CEILING, TBM_SETPOS, TRUE, options.ceiling_tenths);
    CheckDlgButton(dlg, IDC_OUT_MONO, options.mono ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, IDC_OUT_SWAP, options.swap ? BST_CHECKED : BST_UNCHECKED);
    ShowValues(dlg);
}

// Reads the controls back into an options struct and clamps every field to its valid range.
MaximusOutputOptions Collect(HWND dlg) {
    MaximusOutputOptions options = maximus_output::defaults;
    options.balance = SliderPos(dlg, IDC_OUT_BALANCE);
    options.loudness = SliderPos(dlg, IDC_OUT_LOUDNESS);
    options.ceiling_tenths = SliderPos(dlg, IDC_OUT_CEILING);
    options.mono = IsDlgButtonChecked(dlg, IDC_OUT_MONO) == BST_CHECKED ? 1 : 0;
    options.swap = IsDlgButtonChecked(dlg, IDC_OUT_SWAP) == BST_CHECKED ? 1 : 0;
    maximus_output::sanitize(options);
    return options;
}

// ERROR_FILE_NOT_FOUND only means that the effect is not installed: the user's copy was saved.
void Store(OutputView& view, const MaximusOutputOptions& options) {
    if (Same(options, view.stored)) return;
    const LSTATUS status = WriteOutputOptions(options);
    view.storeStatus = status == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : status;
    if (view.storeStatus == ERROR_SUCCESS) view.stored = options;
}

// Stores the current control values at once and cancels the pending delayed store (OK and the delay timer use this).
void Flush(HWND dlg, OutputView& view) {
    KillTimer(dlg, kStoreTimer);
    Store(view, Collect(dlg));
}

// Any edit refreshes the labels and restarts the short timer, so a slider drag results in one store after it pauses.
void Edited(HWND dlg) {
    ShowValues(dlg);
    SetTimer(dlg, kStoreTimer, kStoreDelayMs, nullptr);
}

// Undoes everything stored while the dialog was open by writing the opening options back, then closes.
void Cancel(HWND dlg, OutputView& view) {
    KillTimer(dlg, kStoreTimer);
    Store(view, view.opened);
    EndDialog(dlg, IDCANCEL);
}

// Dialog procedure. Slider moves (WM_HSCROLL) and the check boxes call Edited; OK flushes and closes only if the store
// succeeded, so a failed write is reported rather than silently lost.
INT_PTR CALLBACK OutputProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        auto* view = reinterpret_cast<OutputView*>(lParam);
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        TranslateDialog(dlg);
        view->look.Attach(dlg);
        SetupSlider(dlg, IDC_OUT_BALANCE, -maximus_output::kMaxBalance, maximus_output::kMaxBalance, 10);
        SetupSlider(dlg, IDC_OUT_LOUDNESS, 0, maximus_output::kMaxLoudness, 10);
        SetupSlider(dlg, IDC_OUT_CEILING, maximus_output::kMinCeilingTenths, maximus_output::kMaxCeilingTenths, 10);
        ReadOutputOptions(view->opened);
        view->stored = view->opened;
        Show(dlg, view->opened);
        return TRUE;
    }
    OutputView* view = ViewOf(dlg);
    if (!view) return FALSE;
    if (view->look.Handle(dlg, message, wParam, lParam)) return TRUE;
    switch (message) {
    case WM_TIMER:
        if (wParam == kStoreTimer) Flush(dlg, *view);
        return TRUE;
    case WM_HSCROLL:
        if (const int id = SliderOf(lParam); id == IDC_OUT_BALANCE || id == IDC_OUT_LOUDNESS || id == IDC_OUT_CEILING) {
            Edited(dlg);
            return TRUE;
        }
        return FALSE;
    case WM_CLOSE:
        Cancel(dlg, *view);
        return TRUE;
    case WM_COMMAND:
        if (HIWORD(wParam) != BN_CLICKED) return FALSE;
        switch (LOWORD(wParam)) {
        case IDC_OUT_MONO:
        case IDC_OUT_SWAP:
            Edited(dlg);
            return TRUE;
        case IDC_OUT_RESET:
            Show(dlg, maximus_output::defaults);
            Edited(dlg);
            return TRUE;
        case IDCANCEL:
            Cancel(dlg, *view);
            return TRUE;
        case IDOK:
            Flush(dlg, *view);
            if (view->storeStatus != ERROR_SUCCESS) {
                Report(dlg, Tr(L"Saving the output options"), view->storeStatus);
                return TRUE;
            }
            EndDialog(dlg, IDOK);
            return TRUE;
        default:
            return FALSE;
        }
    default:
        return FALSE;
    }
}

} // namespace

// Runs the dialog modally. The result is true only for OK with options that differ from the ones the dialog opened
// with, which tells the caller that the sound changed.
bool ShowOutputOptions(HWND owner) {
    OutputView view;
    const HWND root = owner ? GetAncestor(owner, GA_ROOT) : nullptr;
    const INT_PTR result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_OUTPUT_OPTIONS), root,
                                           OutputProc, reinterpret_cast<LPARAM>(&view));
    if (result == -1) {
        Report(root, Tr(L"Opening the output options"), static_cast<LSTATUS>(GetLastError()));
        return false;
    }
    return result == IDOK && !Same(view.stored, view.opened);
}

} // namespace maximus_studio::pages
