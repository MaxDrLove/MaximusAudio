#pragma once
// StudioLook.h - the purple look shared by the studio window and its pages: a gradient backdrop with a decorative
// equalizer motif, a tinted DWM title bar, and Segoe MDL2 Assets icon glyphs on tabs and buttons.
// One StudioLook belongs to a window; it subclasses the window and its nested page dialogs to paint the backdrop
// behind every transparent control. Everything is GDI and runs on the UI thread of the dialog only.
// In Windows high contrast mode the custom painting is switched off and the native appearance is used.
#include "resource.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <algorithm>
#include <array>
#include <cstdint>

namespace maximus_studio {

// Visual resources owned by the modal dialog, never by the audio thread.
// An instance is attached to one root window (Attach for each page, Refresh on DPI, theme or size changes); it keeps
// the backdrop brush, the icon image lists and the icon font alive until it is destroyed.
class StudioLook {
    // Deep purple of the header band; also used for the title bar and as the first color row of the gradient.
    static constexpr COLORREF caption = RGB(78, 35, 115);

    // Colors the DWM frame to match the header. With high contrast on, the system defaults are restored. E_INVALIDARG is
    // not logged: Windows builds that do not know a color attribute (they were added in Windows 11) reject it that way
    // and the native frame is simply kept.
    static void TintCaption(HWND root, bool contrast) {
        const auto color = [&](DWMWINDOWATTRIBUTE attribute, COLORREF rgb) {
            const COLORREF value = contrast ? DWMWA_COLOR_DEFAULT : rgb;
            const HRESULT hr = DwmSetWindowAttribute(root, attribute, &value, sizeof(value));
            if (FAILED(hr) && hr != E_INVALIDARG)
                OutputDebugStringW(L"Maximus Audio: DWM color unavailable, native frame kept.\n");
        };
        color(DWMWA_CAPTION_COLOR, caption);
        color(DWMWA_TEXT_COLOR, RGB(255, 249, 255));
        color(DWMWA_BORDER_COLOR, RGB(135, 80, 163));
    }

    // Buttons that get an icon: control id and the Segoe MDL2 Assets code point of the glyph. Several buttons share a
    // glyph (every reset button, for instance). The icon image lists are built in this order, one per entry.
    struct Action { int id; wchar_t glyph; };
    static constexpr Action actions[] = {
        {IDC_EFFECTS, L'\uE790'}, {IDC_EQ_RESET, L'\uE7A7'}, {IDC_NEUTRAL, L'\uE7A7'},
        {IDC_EDIT_PROFILE, L'\uE70F'}, {IDC_SAVE, L'\uE74E'}, {IDC_DELETE, L'\uE74D'},
        {IDC_RESCAN, L'\uE72C'}, {IDC_DEFAULT_INPUT, L'\uE73E'},
        {IDC_WINDOWS_PROPERTIES, L'\uE713'}, {IDC_QUALITY, L'\uE9D9'}, {IDC_SPATIAL_SETTINGS, L'\uE713'},
        {IDC_VIS_RESET, L'\uE7A7'}, {IDC_VIS_FULL, L'\uE740'}, {IDC_ROOM_RESET, L'\uE7A7'},
        {IDC_SESSION_RESET, L'\uE7A7'}, {IDC_PREAMP_RESET, L'\uE7A7'}, {IDC_PREAMP_LINK, L'\uE767'},
        {IDC_PLAYER_PLAY, L'\uE768'}, {IDC_PLAYER_STOP, L'\uE71A'}, {IDC_PLAYER_OPEN, L'\uE8E5'},
        {IDC_PLAYER_DOWNLOAD, L'\uE896'}, {IDC_PLAYER_CONVERT, L'\uE8AB'}, {IDC_PLAYER_FULLSCREEN, L'\uE740'},
        {IDC_PLAYER_RECORD, L'\uE7C8'},
        {IDC_HP_ONLINE, L'\uE721'},
        {IDC_PLAYER_BROWSER, L'\uE774'}, {IDC_PLAYER_TEST_LINK, L'\uE73E'}, {IDC_PLAYER_FIND, L'\uE721'},
        {IDC_PLAYER_UPDATE, L'\uE72C'}, {IDC_PLAYER_SAVE, L'\uE734'},
        {IDC_PLAYER_REMOVE, L'\uE74D'}, {IDC_PLAYER_ENQUEUE, L'\uECC8'}, {IDC_PLAYER_PREVIOUS, L'\uE892'},
        {IDC_PLAYER_NEXT, L'\uE893'}, {IDC_PLAYER_SUBTITLES, L'\uE7F0'}, {IDC_PLAYER_CAST, L'\uEC15'},
        {IDC_PLAYER_DETACH, L'\uE8A7'}, {IDC_SETTINGS, L'\uE713'}, {IDC_POWER, L'\uE7E8'},
        {IDC_SET_PROXIES, L'\uE774'}, {IDC_PROXY_REFRESH, L'\uE72C'}, {IDC_PROXY_CLEAR, L'\uE74D'},
        {IDC_OUTPUT_LINK, L'\uE713'}, {IDC_OUT_RESET, L'\uE7A7'},
        {IDC_KARAOKE_SEARCH, L'\uE721'}, {IDC_KARAOKE_RESTART, L'\uE72C'},
        // Glyphs chosen at runtime (SetGlyph): add, delete, back, pause.
        {0, L'\uE710'}, {0, L'\uE894'}, {0, L'\uE73F'}, {0, L'\uE769'}
    };
    // Foreground purple of icon buttons and of the icon-font static controls.
    static constexpr COLORREF glyphColor = RGB(86, 35, 135);
    // Image lists of the current DPI: one for the tab strip and one per entry of actions. Refresh builds a new set aside
    // and swaps it in, so the destructor here frees the previous one.
    struct Icons {
        HIMAGELIST tabs{};
        std::array<HIMAGELIST, std::size(actions)> buttons{};
        ~Icons() {
            if (tabs) ImageList_Destroy(tabs);
            for (auto list : buttons) if (list) ImageList_Destroy(list);
        }
    } icons_;
    // Window whose client area the backdrop covers; child coordinates are mapped into it.
    HWND root_{};
    // Pattern brush made of the whole backdrop bitmap; null in high contrast or when the drawing failed.
    HBRUSH backdrop_{};
    SIZE size_{}; // client size the backdrop was built for
    HFONT glyphs_{};
    UINT dpi_{96};
    LONG header_{}; // height in pixels of the dark band at the top; 0: 8 % of the window (the studio window)

    // Builds the background of the whole client area as one bitmap and returns a pattern brush made of it (null for an
    // empty window or when GDI fails: the caller then keeps the native look). header is the fixed height of the band in
    // pixels for a dialog; 0 means the studio window, whose band is a share of the height.
    static HBRUSH Backdrop(HWND root, const RECT& r, LONG header) {
        if (!r.right || !r.bottom) return nullptr;
        HDC screen = GetDC(root), dc = screen ? CreateCompatibleDC(screen) : nullptr;
        HBITMAP image = dc ? CreateCompatibleBitmap(screen, r.right, r.bottom) : nullptr;
        HBRUSH brush{};
        if (image) {
            auto old = SelectObject(dc, image);
            // Corner colors of a grid of 4 columns by 5 rows, top to bottom: the caption purple, a saturated row from
            // magenta to teal, then light pastels.
            constexpr COLORREF stops[][4] = {
                {caption, caption, caption, caption},
                {RGB(165,40,130), RGB(104,48,143), RGB(74,54,151), RGB(18,107,139)},
                {RGB(244,181,224), RGB(255,232,248), RGB(237,226,255), RGB(164,229,245)},
                {RGB(238,207,250), RGB(255,247,252), RGB(243,246,255), RGB(198,240,244)},
                {RGB(233,162,221), RGB(238,208,248), RGB(211,211,255), RGB(135,218,237)}
            };
            // A dialog has a fixed band; the window above it keeps its proportions.
            const LONG band = header > 0 ? std::min(header, r.bottom / 3) : 0;
            // Vertical position of the five grid rows: 0, the band height (8 percent of the window, or the fixed header
            // height of a dialog), twice that, 70 percent of the height and the bottom. In a dialog the fourth row is
            // never above 2 * band + 1, so the rows stay in increasing order.
            const LONG y[] = {0, band ? band : r.bottom * 8 / 100, band ? 2 * band : r.bottom * 16 / 100,
                              band ? std::max(r.bottom * 70 / 100, 2 * band + 1) : r.bottom * 70 / 100, r.bottom};
            // 20 vertices (4 x 5) and 24 triangles (two for each of the 12 cells): GradientFill blends the corner
            // colors across each cell. Its channels are 16 bit, hence the multiplication by 257 below (255 maps to 65535).
            TRIVERTEX points[20]{};
            GRADIENT_TRIANGLE mesh[24]{};
            int n = 0;
            for (ULONG j = 0; j < 5; ++j) for (ULONG i = 0; i < 4; ++i) {
                auto& p = points[4*j+i];
                const COLORREF c = stops[j][i];
                p.x = r.right * static_cast<LONG>(i) / 3; p.y = y[j];
                p.Red = GetRValue(c) * 257; p.Green = GetGValue(c) * 257; p.Blue = GetBValue(c) * 257;
                if (j < 4 && i < 3) {
                    const ULONG k = 4*j+i;
                    mesh[n++] = {k, k+1, k+4}; mesh[n++] = {k+1, k+5, k+4};
                }
            }
            const BOOL painted = GradientFill(dc, points, ARRAYSIZE(points), mesh, ARRAYSIZE(mesh), GRADIENT_FILL_TRIANGLE);
            // Relative heights of the 18 bars of the decorative equalizer motif drawn in the header.
            constexpr int beats[] = {2,4,7,5,10,6,3,5,8,4,7,11,6,3,5,2,4,1};
            // The bars end before the power button, which stays glued to the right edge when the window is small.
            const LONG start = r.right * 49 / 100;
            LONG room = r.right - start;
            RECT power{};
            if (HWND button = GetDlgItem(root, IDC_POWER); button && GetWindowRect(button, &power)) {
                MapWindowPoints(nullptr, root, reinterpret_cast<POINT*>(&power), 2);
                room = std::min(room, power.left - MulDiv(12, static_cast<int>(GetDpiForWindow(root)), 96) - start);
            }
            const int pitch = static_cast<int>(std::max(2L, std::min(r.right / 105, room * 2 / 35)));
            const int middle = band ? band / 2 : r.bottom * 4 / 100;
            // Bars are mirrored around the middle line of the band, drawn without outline, and their color fades from
            // pink to cyan along the row.
            SelectObject(dc, GetStockObject(NULL_PEN));
            SelectObject(dc, GetStockObject(DC_BRUSH));
            for (int i = 0; i < ARRAYSIZE(beats); ++i) {
                const int x = start + i * pitch, h = std::max(2L, band ? band * beats[i] / 41 : r.bottom * beats[i] / 510);
                SetDCBrushColor(dc, RGB(245 - 8*i, 138 + 5*i, 239 + i/2));
                RoundRect(dc, x, middle-h, x+pitch/2+1, middle+h, pitch/2, pitch/2);
            }
            SelectObject(dc, old);
            // The pattern brush keeps its own copy of the bitmap, so the image is released right after.
            if (painted) brush = CreatePatternBrush(image);
            DeleteObject(image);
        }
        if (dc) DeleteDC(dc);
        if (screen) ReleaseDC(root, screen);
        return brush;
    }

    // Draws one icon-font character into a 32-bit image list entry. GDI text has no alpha, so the glyph is drawn white on
    // black and the resulting brightness becomes the alpha channel; the color is the glyph purple, premultiplied by
    // that alpha as image lists expect.
    static bool AddGlyph(HIMAGELIST list, HDC dc, wchar_t glyph, int size) {
        if (!list) return false;
        BITMAPINFO info{ {sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB} };
        void* bits{};
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap) return false;
        auto old = SelectObject(dc, bitmap);
        RECT bounds{0, 0, size, size};
        FillRect(dc, &bounds, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        DrawTextW(dc, &glyph, 1, &bounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        GdiFlush();
        auto* pixel = static_cast<uint32_t*>(bits);
        for (int i = 0; i < size*size; ++i) {
            const auto alpha = pixel[i] & 255;
            pixel[i] = (alpha << 24) | ((86*alpha/255) << 16) | ((35*alpha/255) << 8) | (135*alpha/255);
        }
        SelectObject(dc, old);
        const bool ok = ImageList_Add(list, bitmap, nullptr) >= 0;
        DeleteObject(bitmap);
        return ok;
    }

    // A themed child (group box caption, check box) asks its parent to erase through the child's own DC, whose
    // viewport origin has been moved to the child: the brush origin is in device units and has to follow.
    HBRUSH Align(HDC dc, HWND child) const {
        POINT p{}, moved{};
        MapWindowPoints(child, root_, &p, 1);
        GetViewportOrgEx(dc, &moved);
        SetBrushOrgEx(dc, moved.x - p.x, moved.y - p.y, nullptr);
        return backdrop_;
    }

    // Window procedure of the subclass installed on the studio window and on every nested page (subclass id 1, the
    // StudioLook is the reference data). It paints the shared backdrop behind transparent controls: the erase fills with
    // the pattern brush, and the control color messages return the brush (aligned to each child so that the pattern is
    // continuous) with a transparent text background. Edit fields keep the native colors for contrast, group boxes get
    // a hollow brush so the backdrop shows through. Without a backdrop (high contrast) everything is left to Windows.
    static LRESULT CALLBACK Paint(HWND window, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) {
        auto& self = *reinterpret_cast<StudioLook*>(data);
        if (msg == WM_NCDESTROY) RemoveWindowSubclass(window, Paint, 1);
        if (self.backdrop_) {
            HDC dc = reinterpret_cast<HDC>(w);
            if (msg == WM_ERASEBKGND) {
                RECT client{};
                GetClientRect(window, &client);
                FillRect(dc, &client, self.Align(dc, window));
                return TRUE;
            }
            if (msg == WM_CTLCOLORDLG) return reinterpret_cast<LRESULT>(self.Align(dc, window));
            if (msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLORBTN) {
                HWND child = reinterpret_cast<HWND>(l);
                wchar_t type[16]{};
                GetClassNameW(child, type, ARRAYSIZE(type));
                if (_wcsicmp(type, L"Edit") != 0) { // Keep the native contrast of read-only fields.
                    // Text color: white on the header band (page title and brand), purple for enabled icon labels,
                    // otherwise the system text color (gray when disabled).
                    const int id = GetDlgCtrlID(child);
                    const bool header = window == self.root_ && (id == IDC_PAGE_TITLE || id == IDC_BRAND);
                    const bool enabled = IsWindowEnabled(child);
                    SetTextColor(dc, header ? RGB(255,255,255) : IsGlyph(id) && enabled ? glyphColor
                                                               : GetSysColor(enabled ? COLOR_BTNTEXT : COLOR_GRAYTEXT));
                    SetBkMode(dc, TRANSPARENT);
                    if (!_wcsicmp(type, L"Button") && (GetWindowLongPtrW(child, GWL_STYLE) & BS_TYPEMASK) == BS_GROUPBOX)
                        return reinterpret_cast<LRESULT>(GetStockObject(HOLLOW_BRUSH));
                    return reinterpret_cast<LRESULT>(self.Align(dc, child));
                }
            }
        }
        return DefSubclassProc(window, msg, w, l);
    }

    // Static controls with ids in this range display one icon-font character (they get the glyph font in Buttons).
    static bool IsGlyph(int id) { return id >= IDC_GLYPH && id <= IDC_GLYPH_LAST; }

    // Visits the direct children that are dialogs themselves (class #32770), that is the nested pages.
    template <typename Visit>
    static void ForEachNested(HWND page, Visit&& visit) {
        for (HWND child = GetWindow(page, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            wchar_t type[16]{};
            GetClassNameW(child, type, ARRAYSIZE(type));
            if (!wcscmp(type, L"#32770")) visit(child);
        }
    }

    // The glyph chosen by SetGlyph (GWLP_USERDATA of the button) takes priority over the one from the ID.
    void Apply(HWND button) const {
        const auto glyph = static_cast<wchar_t>(GetWindowLongPtrW(button, GWLP_USERDATA));
        const int id = GetDlgCtrlID(button);
        size_t found = std::size(actions);
        for (size_t i = 0; i < std::size(actions) && found == std::size(actions); ++i)
            if (glyph && actions[i].glyph == glyph) found = i;
        for (size_t i = 0; i < std::size(actions) && found == std::size(actions); ++i)
            if (id && actions[i].id == id) found = i;
        if (found == std::size(actions)) return;
        BUTTON_IMAGELIST image{icons_.buttons[found] ? icons_.buttons[found] : BCCL_NOGLYPH,
                               {MulDiv(3, dpi_, 96), 0, 0, 0}, BUTTON_IMAGELIST_ALIGN_LEFT};
        Button_SetImageList(button, &image);
    }

    // Gives each known button of a page its icon and each glyph static control the icon font.
    void Buttons(HWND page) const {
        for (const auto& action : actions)
            if (action.id) if (auto button = GetDlgItem(page, action.id)) Apply(button);
        if (glyphs_) for (HWND child = GetWindow(page, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
            if (IsGlyph(GetDlgCtrlID(child))) SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(glyphs_), TRUE);
    }

    // Re-applies the icons to the pages that were attached, at any nesting depth.
    void RefreshPages(HWND parent) const {
        ForEachNested(parent, [this](HWND page) {
            DWORD_PTR data{};
            if (GetWindowSubclass(page, Paint, 1, &data)) Buttons(page);
            RefreshPages(page);
        });
    }

    // A slider keeps the background it was painted on until its theme changes, hidden pages included: it has to be
    // told that the backdrop is a new one.
    static void ResetSliders(HWND parent) {
        for (HWND child = GetWindow(parent, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            wchar_t type[24]{};
            GetClassNameW(child, type, ARRAYSIZE(type));
            if (!_wcsicmp(type, TRACKBAR_CLASSW)) SendMessageW(child, WM_THEMECHANGED, 0, 0);
            ResetSliders(child);
        }
    }

public:
    StudioLook() = default;
    StudioLook(const StudioLook&) = delete;
    StudioLook& operator=(const StudioLook&) = delete;
    ~StudioLook() {
        if (backdrop_) DeleteObject(backdrop_);
        if (glyphs_) DeleteObject(glyphs_);
    }

    // Hooks the backdrop painting into a page and into the pages nested in it; call it once a page has been created.
    void Attach(HWND page) {
        if (!SetWindowSubclass(page, Paint, 1, reinterpret_cast<DWORD_PTR>(this)))
            OutputDebugStringW(L"Maximus Audio: page appearance unavailable.\n");
        Buttons(page);
        ForEachNested(page, [this](HWND nested) { Attach(nested); });
    }

    // A modal dialog: the band holds the brand and the title and is `pixels` high whatever the size of the dialog.
    void SetHeader(LONG pixels) { header_ = pixels; }

    // Swaps the icon of a button at runtime (play and pause, add and delete). The glyph is stored in the button so that
    // later refreshes after a DPI change keep it.
    void SetGlyph(HWND button, wchar_t glyph) const {
        if (!button) return;
        SetWindowLongPtrW(button, GWLP_USERDATA, static_cast<LONG_PTR>(glyph));
        Apply(button);
        InvalidateRect(button, nullptr, TRUE);
    }

    // The background is one bitmap of the whole client area: a new size needs a new one, not new glyphs. A failure
    // keeps the previous brush.
    void Resize(HWND root) {
        RECT client{};
        GetClientRect(root, &client);
        if (!backdrop_ || (client.right == size_.cx && client.bottom == size_.cy)) return;
        HBRUSH brush = Backdrop(root, client, header_);
        if (!brush) return;
        DeleteObject(backdrop_);
        backdrop_ = brush;
        size_ = {client.right, client.bottom};
        ResetSliders(root);
        RedrawWindow(root, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }

    // Rebuilds everything that depends on the DPI, the theme or high contrast: backdrop, title bar tint, icon image
    // lists and the icon font. tabGlyphs lists one character per tab. In high contrast no custom painting is left (the
    // brush is null and the native frame colors return). A failure never leaves a half-built state: the new icons are
    // made aside, swapped in, and the old ones are freed afterwards.
    void Refresh(HWND root, const wchar_t* tabGlyphs) {
        root_ = root;
        dpi_ = GetDpiForWindow(root);
        HIGHCONTRASTW hc{sizeof(hc)};
        const bool contrast = !SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) || (hc.dwFlags & HCF_HIGHCONTRASTON);
        RECT client{};
        GetClientRect(root, &client);
        HBRUSH brush = contrast ? nullptr : Backdrop(root, client, header_);
        TintCaption(root, contrast || !brush);
        if (!contrast && !brush) OutputDebugStringW(L"Maximus Audio: native fallback background.\n");
        if (backdrop_) DeleteObject(backdrop_);
        backdrop_ = brush;
        size_ = {client.right, client.bottom};
        Icons next;
        if (!contrast) {
            // Icons are 16 units square at 96 dpi; the font is smaller than that, so the glyphs stay inside the cell.
            const int size = MulDiv(16, dpi_, 96);
            HDC dc = CreateCompatibleDC(nullptr);
            HFONT font = CreateFontW(-MulDiv(14, dpi_, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
            bool ok = dc && font;
            if (ok) {
                auto old = SelectObject(dc, font);
                SetTextColor(dc, RGB(255,255,255)); SetBkMode(dc, TRANSPARENT);
                next.tabs = ImageList_Create(size, size, ILC_COLOR32, static_cast<int>(wcslen(tabGlyphs)), 0);
                for (auto p = tabGlyphs; *p; ++p) ok = AddGlyph(next.tabs, dc, *p, size) && ok;
                for (size_t i = 0; i < std::size(actions); ++i) {
                    next.buttons[i] = ImageList_Create(size, size, ILC_COLOR32, 1, 0);
                    ok = AddGlyph(next.buttons[i], dc, actions[i].glyph, size) && ok;
                }
                SelectObject(dc, old);
            }
            if (font) DeleteObject(font);
            if (dc) DeleteDC(dc);
            if (!ok) OutputDebugStringW(L"Maximus Audio: glyph unavailable; commands still labeled.\n");
        }
        std::swap(icons_.tabs, next.tabs);
        icons_.buttons.swap(next.buttons);
        // The old font is deleted only after Buttons and RefreshPages have moved every control to the new one.
        HFONT previous = glyphs_;
        glyphs_ = CreateFontW(-MulDiv(13, dpi_, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
        TabCtrl_SetImageList(GetDlgItem(root, IDC_SECTION), icons_.tabs);
        Buttons(root);
        RefreshPages(root);
        if (previous) DeleteObject(previous);
        ResetSliders(root);
        RedrawWindow(root, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }
};
}
