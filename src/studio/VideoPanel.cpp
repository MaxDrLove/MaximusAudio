// VideoPanel.cpp - the video panel of the Player page (API in VideoPanel.h). The panel shows the picture of a video,
// an idle message, or a visualizer standing in for media that has no picture, plus an optional subtitle band.
// The picture is drawn by Media Engine or WebView2 on a child window called the surface. Moving the surface between
// the panel, a separate video window (normal or compact in a screen corner) and full screen only changes its parent,
// so playback is never recreated. Three window classes live here: surface, panel and the separate window.
// Each panel keeps a State in GWLP_USERDATA. All of it runs on the UI thread.
#include "VideoPanel.h"

#include "FullScreenCursor.h"
#include "StudioCore.h"
#include "resource.h"

#include <algorithm>
#include <new>
#include <utility>

namespace maximus_studio::video {
namespace {

// The surface is the child the player draws on; the separate video window has its own class (the panel class is
// declared in VideoPanel.h because the Player page creates it).
constexpr wchar_t kSurfaceClass[] = L"MaximusAudio.VideoSurface";
constexpr wchar_t kWindowClass[] = L"MaximusAudio.VideoWindow";
// The surface is a window of its own and receives its own mouse messages, so a double click is passed on to the panel
// which then notifies the page.
constexpr UINT WM_SURFACE_DBLCLK = WM_APP + 1; // surface -> panel

// State of one panel, created with the panel (WM_NCCREATE) and freed with it (WM_NCDESTROY). panel: the control in the
// page. surface: the child the player draws on. window: the separate video window, null while the surface is in the
// panel. picture: the surface is shown. subtitles: the band under the picture is reserved. placement: where the
// separate window was before full screen, so that leaving full screen restores it.
struct State {
    HWND panel = nullptr, surface = nullptr, window = nullptr;
    HWND visual = nullptr; // visualizer standing in for the picture: child of the panel or of the separate window
    HFONT font = nullptr; // dialog font (WM_SETFONT)
    HFONT subtitleFont = nullptr;
    int subtitlePixels = 0;
    std::wstring subtitle;
    bool picture = false, subtitles = false, fullScreen = false;
    bool returnAfterFullScreen = false; // full screen requested from the panel
    FullScreenCursor cursor;
    SIZE minimum{};                     // minimum picture (DIP) in the separate window
    WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT)};
    ~State() {
        if (subtitleFont) DeleteObject(subtitleFont);
    }
};

// The State of a panel; null for a window that is gone or has none.
State* StateOf(HWND panel) {
    return panel && IsWindow(panel) ? reinterpret_cast<State*>(GetWindowLongPtrW(panel, GWLP_USERDATA)) : nullptr;
}
// The window that currently holds the surface: the separate window if there is one, otherwise the panel.
HWND Container(const State& s) { return s.window ? s.window : s.panel; }

// Moves the surface (and the stand-in visualizer) to another parent. The media engine or web page keeps running:
// only the parent window changes.
void Reparent(State& s, HWND parent) {
    SetParent(s.surface, parent);
    if (s.visual) SetParent(s.visual, parent);
}

void ReleaseVisual(State& s) {
    const HWND visual = std::exchange(s.visual, nullptr);
    if (visual && IsWindow(visual)) DestroyWindow(visual);
}

// Sends a WM_COMMAND notification (the kLayoutChanged family of VideoPanel.h) to the page, as a standard control would.
void Notify(const State& s, WORD code) {
    if (const HWND page = GetParent(s.panel))
        SendMessageW(page, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(s.panel), code), reinterpret_cast<LPARAM>(s.panel));
}

// Size (pixels) of the separate window whose client area measures `client` DIP.
SIZE FrameFor(SIZE client, int dpi) {
    RECT frame{0, 0, MulDiv(client.cx, dpi, 96), MulDiv(client.cy, dpi, 96)};
    AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, static_cast<UINT>(dpi));
    return {frame.right - frame.left, frame.bottom - frame.top};
}

// Subtitle text height in pixels: one eighteenth of the container height, kept between 11 and 44 units (at 96 dpi,
// scaled to the real DPI) so it stays readable in a small window and not huge in full screen.
int SubtitlePixels(HWND container) {
    RECT client{};
    GetClientRect(container, &client);
    const int dpi = static_cast<int>(GetDpiForWindow(container));
    return std::clamp(static_cast<int>(client.bottom / 18), MulDiv(11, dpi, 96), MulDiv(44, dpi, 96));
}

// Height of the strip under the picture that is reserved for subtitles; zero when subtitles are off.
int BandHeight(const State& s, HWND container) {
    if (!s.subtitles) return 0;
    const int pixels = SubtitlePixels(container);
    return pixels * 3 + pixels / 2; // two lines and their margins
}

// The subtitle strip: the bottom of the container, never taller than the container itself.
RECT BandRect(const State& s, HWND container) {
    RECT band{};
    GetClientRect(container, &band);
    band.top = std::max(band.top, band.bottom - BandHeight(s, container));
    return band;
}

// The font is cached and recreated only when the size in pixels changes (resize or DPI change).
HFONT SubtitleFont(State& s, int pixels) {
    if (s.subtitleFont && s.subtitlePixels == pixels) return s.subtitleFont;
    if (s.subtitleFont) DeleteObject(s.subtitleFont);
    s.subtitleFont = CreateFontW(-pixels, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    s.subtitlePixels = pixels;
    return s.subtitleFont;
}

// Lays out the container: the surface and the visualizer fill everything above the subtitle band. The surface is hidden
// when there is no picture. The page is told (kLayoutChanged) so that the player can refit itself to the new size.
void Layout(State& s) {
    const HWND container = Container(s);
    RECT client{};
    GetClientRect(container, &client);
    const int height = std::max(0, static_cast<int>(client.bottom) - BandHeight(s, container));
    SetWindowPos(s.surface, nullptr, 0, 0, client.right, height,
                 SWP_NOZORDER | SWP_NOACTIVATE | (s.picture ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    if (s.visual) SetWindowPos(s.visual, nullptr, 0, 0, client.right, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(container, nullptr, TRUE);
    if (s.window) InvalidateRect(s.panel, nullptr, TRUE);
    Notify(s, kLayoutChanged);
}

// Window text as a string (the idle message, or the caption of the visualizer).
std::wstring WindowText(HWND window) {
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(window)) + 1, L'\0');
    text.resize(static_cast<size_t>(GetWindowTextW(window, text.data(), static_cast<int>(text.size()))));
    return text;
}

// Draws wrapped text centered in both directions. DrawText centers only horizontally when it wraps, so the text is
// measured first (DT_CALCRECT) and the box is moved down by half of the free height.
void DrawCentered(HDC dc, const std::wstring& text, RECT box, UINT extra) {
    RECT measure = box;
    const UINT format = DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS | extra;
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &measure, format | DT_CALCRECT);
    box.top += std::max(0L, (box.bottom - box.top - (measure.bottom - measure.top)) / 2);
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &box, format);
}

// Paints panel and separate window alike: black background, then the idle message when there is neither picture nor
// visualizer (on the panel, a note that the picture is in the video window), then the current subtitle in its band.
void Paint(HWND container, State& s) {
    PAINTSTRUCT paint{};
    const HDC dc = BeginPaint(container, &paint);
    RECT client{};
    GetClientRect(container, &client);
    FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
    SetBkMode(dc, TRANSPARENT);
    const int dpi = static_cast<int>(GetDpiForWindow(container));
    const bool elsewhere = container == s.panel && s.window; // the picture is in the separate window
    if ((!s.picture && !s.visual) || elsewhere) {
        const std::wstring text = elsewhere ? std::wstring(Tr(L"The picture is shown in the video window.")) : WindowText(s.panel);
        const HGDIOBJ previous = s.font ? SelectObject(dc, s.font) : nullptr;
        SetTextColor(dc, RGB(170, 170, 170));
        RECT box = client;
        box.bottom -= elsewhere ? 0 : BandHeight(s, container);
        InflateRect(&box, -MulDiv(10, dpi, 96), -MulDiv(10, dpi, 96));
        DrawCentered(dc, text, box, 0);
        if (previous) SelectObject(dc, previous);
    }
    if (!elsewhere && s.subtitles && !s.subtitle.empty()) {
        const int pixels = SubtitlePixels(container);
        const HGDIOBJ previous = SelectObject(dc, SubtitleFont(s, pixels));
        SetTextColor(dc, RGB(255, 255, 255));
        RECT band = BandRect(s, container);
        InflateRect(&band, -pixels / 2, -pixels / 4);
        DrawCentered(dc, s.subtitle, band, 0);
        SelectObject(dc, previous);
    }
    EndPaint(container, &paint);
}

// Turns the separate window into a borderless popup that covers its monitor (the whole monitor rectangle, so that the
// taskbar is covered too), or back into a normal window at the placement saved on entry. SWP_FRAMECHANGED makes
// Windows apply the new style. The full screen cursor helper hides the idle cursor and is released on leaving.
void ApplyFullScreen(State& s, bool full) {
    if (!s.window || s.fullScreen == full) return;
    if (full) {
        s.placement.length = sizeof(s.placement);
        GetWindowPlacement(s.window, &s.placement);
        MONITORINFO monitor{sizeof(monitor)};
        GetMonitorInfoW(MonitorFromWindow(s.window, MONITOR_DEFAULTTONEAREST), &monitor);
        const RECT& r = monitor.rcMonitor;
        SetWindowLongPtrW(s.window, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN);
        SetWindowPos(s.window, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        s.cursor.Leave(s.window);
        SetWindowLongPtrW(s.window, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN);
        SetWindowPlacement(s.window, &s.placement);
        SetWindowPos(s.window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    s.fullScreen = full;
    Layout(s);
}

// The surface paints nothing itself: the media engine or WebView2 renders into it, and an erase would only flicker.
LRESULT CALLBACK SurfaceProc(HWND surface, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_ERASEBKGND:
        return 1; // Media Engine or WebView2 draw the picture
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        BeginPaint(surface, &paint);
        EndPaint(surface, &paint);
        return 0;
    }
    case WM_LBUTTONDBLCLK:
        if (const auto panel = reinterpret_cast<HWND>(GetWindowLongPtrW(surface, GWLP_USERDATA)))
            SendMessageW(panel, WM_SURFACE_DBLCLK, 0, 0);
        return 0;
    default:
        return DefWindowProcW(surface, message, wParam, lParam);
    }
}

// The panel control placed on the Player page. Its State is allocated in WM_NCCREATE (the first message) so that it
// exists for all later messages; the surface child is created in WM_CREATE and holds the panel handle in its user data.
LRESULT CALLBACK PanelProc(HWND panel, UINT message, WPARAM wParam, LPARAM lParam) {
    State* s = reinterpret_cast<State*>(GetWindowLongPtrW(panel, GWLP_USERDATA));
    switch (message) {
    case WM_NCCREATE: {
        auto* created = new (std::nothrow) State;
        if (!created) return FALSE;
        created->panel = panel;
        SetWindowLongPtrW(panel, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(created));
        break;
    }
    case WM_CREATE:
        s->surface = CreateWindowExW(0, kSurfaceClass, L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0, 0, 0, panel,
                                     nullptr, reinterpret_cast<const CREATESTRUCTW*>(lParam)->hInstance, nullptr);
        if (!s->surface) return -1;
        SetWindowLongPtrW(s->surface, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(panel));
        SetWindowLongPtrW(panel, GWL_STYLE, GetWindowLongPtrW(panel, GWL_STYLE) | WS_CLIPCHILDREN); // the stand-ins must not be painted over
        return 0;
    // A separate window, if any, goes away with the panel; its pointer is cleared first so its own WM_DESTROY does
    // not try to move the surface back into a panel that is being destroyed.
    case WM_NCDESTROY:
        if (s) {
            if (s->window) {
                const HWND window = s->window;
                s->window = nullptr;
                DestroyWindow(window);
            }
            SetWindowLongPtrW(panel, GWLP_USERDATA, 0);
            delete s;
        }
        break;
    // While the surface lives in the separate window, that window does the layout and the panel stays untouched.
    case WM_SIZE:
        if (s && s->surface && !s->window) Layout(*s);
        return 0;
    case WM_SETFONT:
        if (s) s->font = reinterpret_cast<HFONT>(wParam);
        if (LOWORD(lParam)) InvalidateRect(panel, nullptr, TRUE);
        return 0;
    case WM_GETFONT:
        return s ? reinterpret_cast<LRESULT>(s->font) : 0;
    // The text is both the idle message and, when a visualizer stands in for the picture, its caption.
    case WM_SETTEXT: {
        const LRESULT result = DefWindowProcW(panel, message, wParam, lParam);
        if (s && s->visual) SendMessageW(s->visual, WM_SETTEXT, 0, lParam);
        InvalidateRect(panel, nullptr, TRUE);
        if (s && s->window) InvalidateRect(s->window, nullptr, TRUE);
        return result;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        if (s) {
            Paint(panel, *s);
            return 0;
        }
        break;
    case WM_LBUTTONDBLCLK:
    case WM_SURFACE_DBLCLK:
        if (s) Notify(*s, kDoubleClicked);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(panel, message, wParam, lParam);
}

// The separate video window, used for the detached picture and for full screen. Its user data holds the panel (given as
// the creation parameter), which owns the State.
LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    const auto panel = reinterpret_cast<HWND>(GetWindowLongPtrW(window, GWLP_USERDATA));
    State* s = StateOf(panel);
    if (s && s->window != window) s = nullptr; // window being closed
    switch (message) {
    case WM_NCCREATE:
        SetWindowLongPtrW(window, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(reinterpret_cast<const CREATESTRUCTW*>(lParam)->lpCreateParams));
        break;
    case WM_SIZE:
        if (s) Layout(*s);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        if (s) {
            Paint(window, *s);
            return 0;
        }
        break;
    // Smallest size: 320 x 200 units, or the frame that the page asked for with SetMinimumPicture if that is larger.
    case WM_GETMINMAXINFO: {
        const int dpi = static_cast<int>(GetDpiForWindow(window));
        auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
        const SIZE frame = s ? FrameFor(s->minimum, dpi) : SIZE{};
        info->ptMinTrackSize = {std::max<LONG>(MulDiv(320, dpi, 96), frame.cx), std::max<LONG>(MulDiv(200, dpi, 96), frame.cy)};
        return 0;
    }
    // Escape leaves full screen; F11 toggles it.
    case WM_KEYDOWN:
        if (s && wParam == VK_ESCAPE && s->fullScreen) {
            SetFullScreen(panel, false);
            return 0;
        }
        if (s && wParam == VK_F11) {
            SetFullScreen(panel, !s->fullScreen);
            return 0;
        }
        break;
    case WM_LBUTTONDBLCLK:
        if (s) Notify(*s, kDoubleClicked);
        return 0;
    // Closing the video window does not stop the media: the surface returns to the panel and the page is notified.
    case WM_CLOSE:
        if (s) {
            Attach(panel);
            Notify(*s, kWindowClosed);
            return 0;
        }
        break;
    case WM_DESTROY:
        // Studio closing (owner window): the surface, engine and web page return to the panel.
        if (s) {
            s->window = nullptr;
            s->fullScreen = s->returnAfterFullScreen = false;
            Reparent(*s, panel);
            Layout(*s);
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

} // namespace

// Registers the three window classes. A class that already exists is not an error, so this can be called again. Only
// the separate window class has the application icon and a black background brush (no white flash while resizing).
bool Register(HINSTANCE instance) {
    const auto add = [instance](const wchar_t* name, WNDPROC proc, UINT style, HBRUSH brush) {
        WNDCLASSEXW type{sizeof(type)};
        type.style = style;
        type.lpfnWndProc = proc;
        type.hInstance = instance;
        type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        type.hbrBackground = brush;
        type.lpszClassName = name;
        if (proc == WindowProc) type.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_MAXIMUS_AUDIO));
        return RegisterClassExW(&type) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    };
    const auto black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    return add(kSurfaceClass, SurfaceProc, CS_DBLCLKS, nullptr) && add(kPanelClass, PanelProc, CS_DBLCLKS, nullptr) &&
           add(kWindowClass, WindowProc, CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW, black);
}

HWND Surface(HWND panel) {
    const State* s = StateOf(panel);
    return s ? s->surface : nullptr;
}

// ---- Public API (VideoPanel.h): what the Player page calls to change what the panel shows ----

// Idle: centered text on black, surface hidden, any stand-in visualizer released.
void ShowText(HWND panel, std::wstring_view text) {
    State* s = StateOf(panel);
    if (!s) return;
    ReleaseVisual(*s);
    s->picture = false;
    SetWindowTextW(panel, std::wstring(text).c_str());
    Layout(*s);
}

// For media without a picture: the visualizer window is created once (as a child of the current container) and the
// caption goes through the panel text, which also reaches the visualizer.
void ShowVisual(HWND panel, std::wstring_view caption) {
    State* s = StateOf(panel);
    if (!s) return;
    const std::wstring text(caption);
    s->picture = false;
    if (!s->visual) {
        const auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(panel, GWLP_HINSTANCE));
        if (RegisterVisualizerPanel(instance))
            s->visual = CreateWindowExW(0, kVisualizerPanelClass, text.c_str(), WS_CHILD | WS_CLIPSIBLINGS | kVisualizerCaption, 0, 0, 0, 0,
                                        Container(*s), nullptr, instance, nullptr);
    }
    SetWindowTextW(panel, text.c_str()); // also the visual's caption, or the text shown if the visualizer is unavailable
    Layout(*s);
}

bool Visual(HWND panel) {
    const State* s = StateOf(panel);
    return s && s->visual;
}

// Switches to the real picture: the visualizer, if any, is destroyed and the surface becomes visible.
void ShowPicture(HWND panel) {
    State* s = StateOf(panel);
    if (!s || s->picture) return;
    ReleaseVisual(*s);
    s->picture = true;
    Layout(*s);
}

bool Picture(HWND panel) {
    const State* s = StateOf(panel);
    return s && s->picture;
}

// Reserves (or frees) the subtitle band under the picture; the current subtitle is dropped either way.
void EnableSubtitles(HWND panel, bool enabled) {
    State* s = StateOf(panel);
    if (!s || s->subtitles == enabled) return;
    s->subtitles = enabled;
    s->subtitle.clear();
    Layout(*s);
}

bool SubtitlesEnabled(HWND panel) {
    const State* s = StateOf(panel);
    return s && s->subtitles;
}

// Only the band is repainted, and only when the text changes: subtitles change several times a minute.
void SetSubtitle(HWND panel, std::wstring_view text) {
    State* s = StateOf(panel);
    if (!s || s->subtitle == text) return;
    s->subtitle = text;
    const HWND container = Container(*s);
    const RECT band = BandRect(*s, container);
    InvalidateRect(container, &band, TRUE);
}

std::wstring Subtitle(HWND panel) {
    const State* s = StateOf(panel);
    return s ? s->subtitle : std::wstring();
}

HWND Window(HWND panel) {
    const State* s = StateOf(panel);
    return s ? s->window : nullptr;
}

// Moves the surface into its own top-level window, owned by the studio. Without a compact size the window is 960 x 580
// units centered on the work area of the studio monitor; with one it is a small overlay in the bottom-right corner,
// shown without taking the focus. Both are limited to the work area (the screen without the taskbar). The window
// takes the icons of the studio. Returns false if the window cannot be created.
bool Detach(HWND panel, SIZE compact) {
    State* s = StateOf(panel);
    if (!s) return false;
    if (s->window) {
        s->returnAfterFullScreen = false; // explicit request: the window stays after full screen
        return true;
    }
    const HWND root = GetAncestor(panel, GA_ROOT);
    const int dpi = static_cast<int>(GetDpiForWindow(panel));
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromWindow(root, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT& work = monitor.rcWork;
    const bool corner = compact.cx > 0 && compact.cy > 0;
    const SIZE frame = corner ? FrameFor(compact, dpi) : SIZE{MulDiv(960, dpi, 96), MulDiv(580, dpi, 96)};
    const int width = std::min<int>(frame.cx, work.right - work.left);
    const int height = std::min<int>(frame.cy, work.bottom - work.top);
    const int margin = corner ? MulDiv(16, dpi, 96) : 0;
    const int x = corner ? std::max<int>(work.left, work.right - width - margin) : work.left + (work.right - work.left - width) / 2;
    const int y = corner ? std::max<int>(work.top, work.bottom - height - margin) : work.top + (work.bottom - work.top - height) / 2;
    const HWND window = CreateWindowExW(0, kWindowClass, L"Maximus Audio", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, width,
                                        height, root, nullptr,
                                        reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(panel, GWLP_HINSTANCE)), panel);
    if (!window) return false;
    if (const auto icon = reinterpret_cast<HICON>(SendMessageW(root, WM_GETICON, ICON_BIG, 0)))
        SendMessageW(window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
    if (const auto icon = reinterpret_cast<HICON>(SendMessageW(root, WM_GETICON, ICON_SMALL, 0)))
        SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
    s->window = window;
    s->returnAfterFullScreen = false;
    Reparent(*s, window);
    ShowWindow(window, corner ? SW_SHOWNOACTIVATE : SW_SHOW);
    Layout(*s);
    if (!corner) SetForegroundWindow(window);
    return true;
}

// Raises the minimum size of the separate window when the page needs more room for its picture. The window is only
// ever enlarged, and left alone while it is minimized, maximized or in full screen.
void SetMinimumPicture(HWND panel, SIZE minimum) {
    State* s = StateOf(panel);
    if (!s) return;
    s->minimum = minimum;
    if (!s->window || s->fullScreen || IsIconic(s->window) || IsZoomed(s->window)) return;
    RECT bounds{};
    GetWindowRect(s->window, &bounds);
    const SIZE frame = FrameFor(minimum, static_cast<int>(GetDpiForWindow(s->window)));
    const int width = std::max<int>(bounds.right - bounds.left, frame.cx);
    const int height = std::max<int>(bounds.bottom - bounds.top, frame.cy);
    if (width != bounds.right - bounds.left || height != bounds.bottom - bounds.top)
        SetWindowPos(s->window, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// Puts the surface back in the panel and destroys the separate window. State is updated before DestroyWindow, so that
// the window's own WM_DESTROY (see WindowProc) finds nothing left to do.
void Attach(HWND panel) {
    State* s = StateOf(panel);
    if (!s || !s->window) return;
    const HWND window = s->window;
    s->window = nullptr;
    s->fullScreen = s->returnAfterFullScreen = false;
    Reparent(*s, panel);
    Layout(*s);
    DestroyWindow(window);
}

bool FullScreen(HWND panel) {
    const State* s = StateOf(panel);
    return s && s->fullScreen;
}

// Full screen always happens in the separate window. Asked from the panel, it detaches first and remembers to attach
// again when full screen ends (returnAfterFullScreen); a window detached on request stays detached.
bool SetFullScreen(HWND panel, bool full) {
    State* s = StateOf(panel);
    if (!s || s->fullScreen == full) return s != nullptr;
    if (full && !s->window) {
        if (!Detach(panel)) return false;
        s->returnAfterFullScreen = true;
    }
    if (!full && s->returnAfterFullScreen) {
        Attach(panel);
        return true;
    }
    ApplyFullScreen(*s, full);
    if (full) {
        SetForegroundWindow(s->window);
        s->cursor.Enter(s->window);
    }
    return true;
}

} // namespace maximus_studio::video
