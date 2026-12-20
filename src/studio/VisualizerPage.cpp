// VisualizerPage.cpp - the Visualizer page of the studio (IDD_VISUALIZER): style, placement, color theme and palette
// of the music visualizer, and the buttons that open it full screen or as a floating always-on-top overlay.
// These are display preferences, not part of a profile: every change is saved at once (Set*Visualizer* functions)
// and the IDC_VIS_PANEL preview follows live. The page is created on first use by StudioWindow, runs on the UI thread
// and is redrawn from the saved state on WM_APP_REFRESH, so the stored settings stay the single source of truth.
#include "StudioPages.h"
#include "StudioLayout.h"
#include <commdlg.h>

namespace maximus_studio::pages {
namespace {

// Style, position and palette are display preferences: saved to the registry at once, shown live by the IDC_VIS_PANEL preview.

// The captions above the swatches: short enough to fit the swatch in every language.
constexpr const wchar_t* kSwatchNames[VisualizerPalette::SlotCount] = {
    TrNoop(L"Gradient 1"), TrNoop(L"Gradient 2"), TrNoop(L"Gradient 3"), TrNoop(L"Accent"), TrNoop(L"Background")};

// Entry of the theme list that matches the colors: 0 is the style's own palette, then one per theme, and "Custom" last.
int ThemeEntry(VisualizerStyle style, const VisualizerPalette& palette) {
    if (palette == DefaultVisualizerPalette(style)) return 0;
    const int theme = MatchVisualizerTheme(palette);
    return theme >= 0 ? 1 + theme : 1 + static_cast<int>(VisualizerThemes().size());
}

// Shows the saved settings in the controls. The placement list only matters for some styles, so it is disabled for the
// others, and the theme list shows which entry the current colors match (see ThemeEntry). The swatches are owner-drawn
// without text, which is why each one also gets a spoken name with its hex color.
void ShowVisuals(HWND dlg) {
    const auto style = CurrentVisualizerStyle();
    const auto palette = CurrentVisualizerPalette(style);
    SendDlgItemMessageW(dlg, IDC_VIS_STYLE, CB_SETCURSEL, static_cast<WPARAM>(style), 0);
    SendDlgItemMessageW(dlg, IDC_VIS_PLACEMENT, CB_SETCURSEL, static_cast<WPARAM>(CurrentVisualizerPlacement()), 0);
    SendDlgItemMessageW(dlg, IDC_VIS_THEME, CB_SETCURSEL, static_cast<WPARAM>(ThemeEntry(style, palette)), 0);
    EnableWindow(GetDlgItem(dlg, IDC_VIS_PLACEMENT), VisualizerStyleUsesPlacement(style));
    CheckDlgButton(dlg, IDC_VIS_ANIMATED, palette.animated ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, IDC_VIS_OVERLAY, VisualizerOverlayVisible() ? BST_CHECKED : BST_UNCHECKED);
    SetDlgItemTextW(dlg, IDC_VIS_HINT, VisualizerStyleHint(style));
    for (int i = 0; i < VisualizerPalette::SlotCount; ++i) {
        const COLORREF c = palette.colors[i];
        // name read by Narrator: the swatch shows no text
        const std::wstring name = TrFormat(L"%ls: #%02X%02X%02X", Tr(kSwatchNames[i]), GetRValue(c), GetGValue(c), GetBValue(c));
        SetDlgItemTextW(dlg, IDC_VIS_COLOR + i, name.c_str());
        InvalidateRect(GetDlgItem(dlg, IDC_VIS_COLOR + i), nullptr, FALSE);
    }
}

// Owner-draw of a color swatch button: a purple frame (magenta while pressed), a white line inside it, then the color,
// so the swatch stays visible whatever color it shows. Frame widths are 2 units scaled to the DPI, at least 1 pixel.
void DrawSwatch(const DRAWITEMSTRUCT& item, COLORREF color) {
    const int edge = std::max(1, MulDiv(2, GetDpiForWindow(item.hwndItem), 96));
    const bool pressed = (item.itemState & ODS_SELECTED) != 0;
    RECT r = item.rcItem;
    HDC dc = item.hDC;
    auto* brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    const auto fill = [&](COLORREF c) { SetDCBrushColor(dc, c); FillRect(dc, &r, brush); };
    fill(pressed ? RGB(165, 40, 130) : RGB(86, 35, 135));
    InflateRect(&r, -edge, -edge);
    fill(RGB(255, 255, 255));
    InflateRect(&r, -edge / 2 - 1, -edge / 2 - 1);
    fill(color);
    if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) {
        InflateRect(&r, -edge, -edge);
        DrawFocusRect(dc, &r);
    }
}

// The system color dialog, opened fully expanded. Its 16 custom color slots are static (the dialog needs an array that
// lives through the call, and the slots the user fills are remembered) and start with the colors of the palette.
// A zero extended error means the user canceled; anything else is a real failure reported in the status line.
bool PickColor(HWND dlg, VisualizerPalette& palette, int slot) {
    static COLORREF custom[16]{};
    std::copy(palette.colors.begin(), palette.colors.end(), custom);
    CHOOSECOLORW choose{sizeof(choose)};
    choose.hwndOwner = GetAncestor(dlg, GA_ROOT);
    choose.rgbResult = palette.colors[slot];
    choose.lpCustColors = custom;
    choose.Flags = CC_FULLOPEN | CC_RGBINIT | CC_ANYCOLOR;
    if (!ChooseColorW(&choose)) {
        if (const DWORD error = CommDlgExtendedError()) Notice(dlg, TrFormat(L"Color picker unavailable (error %lu).", error));
        return false;
    }
    palette.colors[slot] = choose.rgbResult;
    return true;
}
}

// Opens the full screen visualizer (IDC_VIS_FULL), or shows and hides the floating overlay according to the state of
// the IDC_VIS_OVERLAY check box. If the overlay cannot be created the check box is cleared again.
void ShowVisualizerWindow(HWND dlg, int id) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    if (id == IDC_VIS_FULL) {
        ShowVisualizerFullScreen(instance);
        return;
    }
    if (IsDlgButtonChecked(dlg, IDC_VIS_OVERLAY) != BST_CHECKED) {
        CloseVisualizerOverlay();
        return;
    }
    // The tray icon outlives the studio: it receives the view's close notice and relays it.
    const HWND root = GetAncestor(dlg, GA_ROOT);
    const HWND owner = GetWindow(root, GW_OWNER);
    if (!ShowVisualizerOverlay(instance, owner ? owner : root)) {
        CheckDlgButton(dlg, IDC_VIS_OVERLAY, BST_UNCHECKED);
        Notice(dlg, Tr(L"Floating visualizer unavailable."));
        return;
    }
    Notice(dlg, Tr(L"The visualizer stays on top of all windows."));
}

// Dialog procedure of the page. The theme list is built as: the style default first, then one entry per theme, and
// Custom last (the order ThemeEntry relies on). Each user action is saved immediately and the page is then shown
// again from the saved state, so the controls always reflect what is stored (for example the theme list moves to
// Custom after a single color is changed).
INT_PTR CALLBACK VisualsProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_INITDIALOG:
        for (int i = 0; i < static_cast<int>(VisualizerStyle::Count); ++i)
            AddItem(dlg, IDC_VIS_STYLE, VisualizerStyleLabel(static_cast<VisualizerStyle>(i)));
        for (int i = 0; i < static_cast<int>(VisualizerPlacement::Count); ++i)
            AddItem(dlg, IDC_VIS_PLACEMENT, VisualizerPlacementLabel(static_cast<VisualizerPlacement>(i)));
        AddItem(dlg, IDC_VIS_THEME, Tr(L"Style default"));
        for (const auto& theme : VisualizerThemes()) AddItem(dlg, IDC_VIS_THEME, Tr(theme.name));
        AddItem(dlg, IDC_VIS_THEME, Tr(L"Custom"));
        ShowVisuals(dlg);
        layout::Install(dlg, IDD_VISUALIZER);
        return TRUE;
    case WM_APP_REFRESH:
        ShowVisuals(dlg);
        return TRUE;
    // The swatch buttons carry consecutive ids from IDC_VIS_COLOR, one per palette slot.
    case WM_DRAWITEM: {
        const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        const int slot = static_cast<int>(item.CtlID) - IDC_VIS_COLOR;
        if (item.CtlType != ODT_BUTTON || slot < 0 || slot >= VisualizerPalette::SlotCount) return FALSE;
        DrawSwatch(item, CurrentVisualizerPalette(CurrentVisualizerStyle()).colors[slot]);
        return TRUE;
    }
    case WM_COMMAND:
        break;
    default:
        return FALSE;
    }
    const int id = LOWORD(wParam);
    const int code = HIWORD(wParam);
    const auto style = CurrentVisualizerStyle();
    const std::wstring label = VisualizerStyleLabel(style);
    // Enter inside the page is handed to the studio, which saves and applies.
    if (id == IDOK) {
        SendMessageW(GetParent(dlg), WM_COMMAND, IDOK, 0);
        return TRUE;
    }
    if (code == CBN_SELCHANGE && (id == IDC_VIS_STYLE || id == IDC_VIS_PLACEMENT)) {
        const int index = Selected(dlg, id);
        if (index < 0) return TRUE;
        if (id == IDC_VIS_STYLE) SetVisualizerStyle(static_cast<VisualizerStyle>(index));
        else SetVisualizerPlacement(static_cast<VisualizerPlacement>(index));
        ShowVisuals(dlg);
        Notice(dlg, id == IDC_VIS_STYLE ? TrFormat(L"Style “%ls” saved.", VisualizerStyleLabel(static_cast<VisualizerStyle>(index)))
                                        : std::wstring(Tr(L"Position saved.")));
        return TRUE;
    }
    if (code == CBN_SELCHANGE && id == IDC_VIS_THEME) {
        const int entry = Selected(dlg, id);
        const auto& themes = VisualizerThemes();
        if (entry == 0) {
            ResetVisualizerPalette(style);
            Notice(dlg, TrFormat(L"Default colors restored for the “%ls” style.", label.c_str()));
        } else if (entry <= static_cast<int>(themes.size())) {
            const auto& theme = themes[static_cast<size_t>(entry) - 1];
            SetVisualizerPalette(style, theme.palette);
            Notice(dlg, TrFormat(L"Theme “%ls” applied to the “%ls” style.", Tr(theme.name), label.c_str()));
        }
        ShowVisuals(dlg);
        return TRUE;
    }
    if (code != BN_CLICKED) return FALSE;
    auto palette = CurrentVisualizerPalette(style);
    if (id >= IDC_VIS_COLOR && id < IDC_VIS_COLOR + VisualizerPalette::SlotCount) {
        if (!PickColor(dlg, palette, id - IDC_VIS_COLOR)) return TRUE;
        SetVisualizerPalette(style, palette);
        Notice(dlg, TrFormat(L"Color saved for the “%ls” style.", label.c_str()));
    } else if (id == IDC_VIS_ANIMATED) {
        palette.animated = IsDlgButtonChecked(dlg, IDC_VIS_ANIMATED) == BST_CHECKED;
        SetVisualizerPalette(style, palette);
        Notice(dlg, palette.animated ? Tr(L"Colors shift slowly with the music.") : Tr(L"Fixed colors."));
    } else if (id == IDC_VIS_RESET) {
        ResetVisualizerPalette(style);
        Notice(dlg, TrFormat(L"Default colors restored for the “%ls” style.", label.c_str()));
    } else if (id == IDC_VIS_THEME_ALL) {
        // One button for both directions: when the colors are already the original ones of this style, every style
        // goes back to its own defaults; otherwise the current colors are copied to all styles.
        const bool original = palette == DefaultVisualizerPalette(style);
        for (int i = 0; i < static_cast<int>(VisualizerStyle::Count); ++i) {
            const auto each = static_cast<VisualizerStyle>(i);
            if (original) ResetVisualizerPalette(each);
            else SetVisualizerPalette(each, palette);
        }
        Notice(dlg, original ? Tr(L"Default colors restored for all styles.") : Tr(L"These colors now apply to all styles."));
    } else if (id == IDC_VIS_FULL || id == IDC_VIS_OVERLAY) {
        ShowVisualizerWindow(dlg, id);
        return TRUE;
    } else return FALSE;
    ShowVisuals(dlg);
    return TRUE;
}
}
