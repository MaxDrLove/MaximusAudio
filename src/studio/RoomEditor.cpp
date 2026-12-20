// Custom window class (kRoomEditorClass) that draws the top view of the listening room with Direct2D and lets the user
// drag the listener, the speakers and the listener's direction handle, or use the keyboard. The geometry and the
// moves come from RoomEditor.h; this file is only the window: painting, mouse capture, focus, accessibility name.
// It lives on the UI thread. The parent drives it with the ROOMM_* messages and is told of user edits through the
// ROOMN_CHANGED notification (WM_COMMAND); the page that hosts it is SpatialPage.cpp.
#include "StudioCore.h"
#include "RoomEditor.h"

#include <commctrl.h>
#include <d2d1.h>
#include <dwrite.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <new>
#include <string>

using Microsoft::WRL::ComPtr;

namespace maximus_studio {
namespace {

namespace re = room_editor;

// Sizes in device-independent pixels (96 per inch), multiplied by the DPI scale of the window.
constexpr float kInset = 16.0f;         // free band around the room: icons against a wall and the "Front" label fit in it
constexpr float kHeadRadius = 7.0f;
constexpr float kSpeakerHalfWidth = 11.0f, kSpeakerHalfHeight = 8.0f;
constexpr float kGrabRadius = 13.0f;    // pointer reach around an icon
constexpr float kTurnLength = 28.0f;    // head to the direction handle
constexpr float kTurnGrab = 8.0f;
// Half of the opening angle of the field-of-view cone drawn in front of the listener, in degrees.
constexpr float kViewHalfAngleDeg = 32.0f;

// Studio palette: pink marks the listener, cyan the speakers, violet the walls; ink is text, mute the disabled tone.
constexpr D2D1_COLOR_F kPink{1.0f, 0.36f, 0.78f, 1.0f}, kViolet{0.68f, 0.45f, 1.0f, 1.0f}, kCyan{0.30f, 0.86f, 1.0f, 1.0f};
constexpr D2D1_COLOR_F kInk{0.84f, 0.78f, 0.94f, 1.0f}, kMute{0.56f, 0.53f, 0.62f, 1.0f};
constexpr D2D1_COLOR_F kDark{0.05f, 0.02f, 0.12f, 1.0f};

// Per-channel blend from a to b (t = 0..1), alpha included.
D2D1_COLOR_F Lerp(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}
D2D1_COLOR_F Alpha(D2D1_COLOR_F c, float a) { return {c.r, c.g, c.b, a}; }

// Windows system color (COLOR_* index) as an opaque Direct2D color; used when high contrast is on.
D2D1_COLOR_F SystemColor(int index) {
    const COLORREF color = GetSysColor(index);
    return {GetRValue(color) / 255.0f, GetGValue(color) / 255.0f, GetBValue(color) / 255.0f, 1.0f};
}

bool HighContrast() {
    HIGHCONTRASTW contrast{sizeof(contrast)};
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON);
}

// Colors of one paint. High contrast: system colors only, no translucency, no grid.
struct Palette {
    bool contrast = false;
    D2D1_COLOR_F background{}, edge{}, roomFill{}, wall{}, front{}, grid{}, text{}, line{}, pill{}, pillEdge{};
    D2D1_COLOR_F listener{}, listenerEdge{}, view{}, speaker{}, speakerEdge{}, speakerInk{}, focus{};
};

// A disabled control keeps its shapes but every color is pulled 78 percent toward the gray kMute.
Palette PaletteFor(bool enabled) {
    Palette p;
    p.contrast = HighContrast();
    if (p.contrast) {
        const D2D1_COLOR_F window = SystemColor(COLOR_WINDOW), ink = SystemColor(enabled ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT);
        const D2D1_COLOR_F clear{0.0f, 0.0f, 0.0f, 0.0f};
        p.background = window;
        p.edge = p.wall = p.text = ink;
        p.roomFill = p.grid = p.view = clear;
        p.front = SystemColor(enabled ? COLOR_HOTLIGHT : COLOR_GRAYTEXT);
        p.line = SystemColor(COLOR_GRAYTEXT);
        p.pill = window;
        p.pillEdge = ink;
        p.listener = SystemColor(enabled ? COLOR_HIGHLIGHT : COLOR_GRAYTEXT);
        p.listenerEdge = ink;
        p.speaker = SystemColor(COLOR_BTNFACE);
        p.speakerEdge = p.speakerInk = SystemColor(enabled ? COLOR_BTNTEXT : COLOR_GRAYTEXT);
        p.focus = SystemColor(COLOR_HIGHLIGHT);
        return p;
    }
    const auto tint = [enabled](D2D1_COLOR_F color) { return enabled ? color : Alpha(Lerp(color, kMute, 0.78f), color.a); };
    p.roomFill = tint(Alpha(kViolet, 0.10f));
    p.wall = tint(Alpha(kViolet, 0.85f));
    p.front = tint(kCyan);
    p.grid = Alpha(kInk, 0.08f);
    p.text = tint(Alpha(kInk, 0.86f));
    p.line = tint(Alpha(kInk, 0.42f));
    p.pill = D2D1::ColorF(0.07f, 0.02f, 0.13f, 0.88f);
    p.pillEdge = tint(Alpha(kViolet, 0.6f));
    p.listener = tint(kPink);
    p.listenerEdge = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.9f);
    p.view = tint(Alpha(kPink, 0.16f));
    p.speaker = tint(kCyan);
    p.speakerEdge = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f);
    p.speakerInk = kDark;
    p.focus = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.85f);
    return p;
}

// Factories shared by the views (UI thread only), released with the last view.
struct Factories {
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> write;
    ComPtr<ID2D1StrokeStyle> round, dash;
    int views = 0;
};
Factories& Shared() {
    static Factories factories;
    return factories;
}

// Creates the Direct2D and DirectWrite factories and the two shared stroke styles (solid and dashed, round caps)
// on first use; false if any of them cannot be created.
bool EnsureFactories() {
    auto& f = Shared();
    if (!f.d2d && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f.d2d.GetAddressOf()))) return false;
    if (!f.write && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                               reinterpret_cast<IUnknown**>(f.write.GetAddressOf())))) return false;
    for (const auto dash : {D2D1_DASH_STYLE_SOLID, D2D1_DASH_STYLE_DASH}) {
        auto& stroke = dash == D2D1_DASH_STYLE_DASH ? f.dash : f.round;
        const auto properties = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                            D2D1_LINE_JOIN_ROUND, 10.0f, dash);
        if (!stroke && FAILED(f.d2d->CreateStrokeStyle(properties, nullptr, 0, &stroke))) return false;
    }
    return true;
}

// Device resources of one view. A DC render target draws into a memory DC bound per paint; the whole Canvas is reset
// when Direct2D reports a lost target, and the text formats are rebuilt when the DPI scale changes.
struct Canvas {
    ComPtr<ID2D1DCRenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> solid;
    ComPtr<ID2D1LinearGradientBrush> panel, rainbow, shine;
    ComPtr<IDWriteTextFormat> label, bold;
    float textScale = 0.0f;
};

// State of one editor window, owned through GWLP_USERDATA from WM_NCCREATE to WM_NCDESTROY.
// Items are layout items: a speaker index into layout.speaker_m, or re::kLayoutListener.
struct View {
    MaximusRoom room = maximus_room::Default();
    MaximusRoomLayout layout = maximus_room_layout::Default(room);
    int focus = 0;                // selected speaker, or kLayoutListener
    int hot = -1;                 // item or re::kTurnHandle under the pointer
    int drag = -1;                // item or re::kTurnHandle being dragged
    re::PointF grab;              // pointer to the center of the dragged item, in pixels
    bool tracking = false;
    bool moved = false;           // the drag changed the room
    std::wstring name;
    Canvas canvas;
};

View* ViewOf(HWND window) { return reinterpret_cast<View*>(GetWindowLongPtrW(window, GWLP_USERDATA)); }
// DPI scale of the window (1.0 at 96 dpi), applied to every pixel constant above.
float ScaleOf(HWND window) { return GetDpiForWindow(window) / 96.0f; }

// Plan of the whole room for the window's current client rectangle.
re::Plan PlanOf(HWND window, const View& view) {
    RECT client{};
    GetClientRect(window, &client);
    return re::FitPlan(view.room, static_cast<float>(client.right), static_cast<float>(client.bottom), kInset * ScaleOf(window));
}

// What is under the client point (x, y): a layout item, re::kLayoutTurnHandle or -1; reach radii scale with the DPI.
// The focused item is preferred when two overlap.
int PickAt(HWND window, const View& view, int x, int y) {
    const float s = ScaleOf(window);
    return re::PickLayout(view.room, view.layout, PlanOf(window, view), {static_cast<float>(x), static_cast<float>(y)},
                          kGrabRadius * s, kTurnLength * s, kTurnGrab * s, view.focus);
}

const wchar_t* ItemName(const MaximusRoomLayout& layout, int item) {
    if (item == re::kLayoutListener) return Tr(L"Listener");
    const uint32_t bit = re::LayoutSpeakerBit(layout, static_cast<uint32_t>(item));
    return bit == 0 ? Tr(L"Left speaker") : bit == 1 ? Tr(L"Right speaker") : maximus_room_layout::SpeakerName(bit);
}

// Short on-plan marker: L and R for the stereo pair, the channel name for other speakers of a multichannel layout.
std::wstring SpeakerMarker(const MaximusRoomLayout& layout, uint32_t item) {
    const uint32_t bit = re::LayoutSpeakerBit(layout, item);
    if (bit == 0) return Tr(L"L");
    if (bit == 1) return Tr(L"R");
    return maximus_room_layout::SpeakerName(bit);
}

// Distance in metres with two decimals, using the decimal separator of the UI language.
std::wstring Metres(float value) { return re::FormatNumber(value, 2, DecimalPoint()); }

// Accessible name: what a screen reader announces when the focused item changes.
std::wstring Describe(const MaximusRoom& room, const MaximusRoomLayout& layout, int item) {
    const float* position = re::LayoutPosition(room, layout, item);
    std::wstring text = TrFormat(L"Room plan: %ls, %ls m from the left wall, %ls m from the front wall", ItemName(layout, item),
                                 Metres(position[0]).c_str(), Metres(position[1]).c_str());
    if (item == re::kLayoutListener) {
        const int yaw = static_cast<int>(std::lround(room.listener_yaw_deg));
        text += yaw == 0 ? std::wstring(Tr(L", facing the front wall"))
                : yaw < 0 ? TrFormat(L", turned %d° left", -yaw) : TrFormat(L", turned %d° right", yaw);
    }
    return text;
}

// The window text is the accessible name. A name-change event is raised only when `announce` is set, so that a
// drag does not make the screen reader speak at every pixel.
void UpdateName(HWND window, View& view, bool announce) {
    const std::wstring name = Describe(view.room, view.layout, view.focus);
    if (name == view.name) return;
    view.name = name;
    SetWindowTextW(window, name.c_str());
    if (announce) NotifyWinEvent(EVENT_OBJECT_NAMECHANGE, window, OBJID_CLIENT, CHILDID_SELF);
}

// Tells the parent dialog (SpatialPage) that the user edited the room: WM_COMMAND with the ROOMN_CHANGED code.
void Notify(HWND window) {
    SendMessageW(GetParent(window), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(window), ROOMN_CHANGED), reinterpret_cast<LPARAM>(window));
}

// Common tail of every user edit: refresh the name, repaint, notify the parent.
void Changed(HWND window, View& view, bool announce) {
    UpdateName(window, view, announce);
    InvalidateRect(window, nullptr, FALSE);
    Notify(window);
}

// Moves the dragged item to the pointer (x, y in client pixels). `fine` (Shift held) snaps to 1 cm instead of 5 cm.
// The parent is notified only if the room or the layout really changed, which memcmp detects after Sanitize.
void DragTo(HWND window, View& view, int x, int y, bool fine) {
    const MaximusRoom beforeRoom = view.room;
    const MaximusRoomLayout beforeLayout = view.layout;
    const re::Plan plan = PlanOf(window, view);
    if (view.drag == re::kLayoutTurnHandle) {
        view.room.listener_yaw_deg = re::SnapYaw(re::YawFromPixel(view.room, plan, {static_cast<float>(x), static_cast<float>(y)}));
    } else {
        const re::PointF metres = plan.ToMetres(x + view.grab.x, y + view.grab.y);
        re::PlaceLayoutItem(view.room, view.layout, view.drag, metres.x, metres.y, fine ? re::kFineStep : re::kMouseSnap);
    }
    maximus_room_layout::Sanitize(view.layout, view.room);
    if (std::memcmp(&beforeRoom, &view.room, sizeof(beforeRoom)) == 0 &&
        std::memcmp(&beforeLayout, &view.layout, sizeof(beforeLayout)) == 0) return;
    view.moved = true;
    Changed(window, view, false);
}

// The keyboard help is a tooltip: the control has no visible text of its own.
void AddHelp(HWND window) {
    HWND tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, CW_USEDEFAULT,
                               CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, window, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!tip) return;
    SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, static_cast<LPARAM>(280.0f * ScaleOf(window)));
    const std::wstring help = Tr(L"Drag the listener and the speakers. Arrow keys move the selected item (Shift: small steps, Ctrl: large steps), Tab selects the next one, Q and E turn the listener.");
    TTTOOLINFOW tool{};
    tool.cbSize = sizeof(tool);
    tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    tool.hwnd = window;
    tool.uId = reinterpret_cast<UINT_PTR>(window);
    tool.lpszText = const_cast<wchar_t*>(help.c_str());
    SendMessageW(tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
}

// Vertical gradient on the unit square from the given stops; callers set the real start and end points before use.
ComPtr<ID2D1LinearGradientBrush> Linear(ID2D1RenderTarget* t, std::initializer_list<D2D1_GRADIENT_STOP> stops) {
    ComPtr<ID2D1GradientStopCollection> collection;
    ComPtr<ID2D1LinearGradientBrush> brush;
    if (SUCCEEDED(t->CreateGradientStopCollection(stops.begin(), static_cast<UINT32>(stops.size()), &collection)))
        t->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, 0}, {0, 1}), collection.Get(), &brush);
    return brush;
}

// Makes sure the view's render target, brushes and text formats exist for this DPI scale; false (with the canvas
// cleared) if Direct2D cannot provide them, in which case the paint is skipped.
bool EnsureCanvas(Canvas& c, float scale) {
    if (!EnsureFactories()) return false;
    auto& f = Shared();
    if (!c.target) {
        const auto properties = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        if (FAILED(f.d2d->CreateDCRenderTarget(&properties, &c.target))) return false;
        auto* t = c.target.Get();
        c.panel = Linear(t, {{0.0f, D2D1::ColorF(0.17f, 0.06f, 0.29f, 0.96f)}, {1.0f, D2D1::ColorF(0.06f, 0.02f, 0.13f, 0.96f)}});
        c.rainbow = Linear(t, {{0.0f, kPink}, {0.5f, kViolet}, {1.0f, kCyan}});
        // Highlight laid over the top half of the speaker cabinets.
        c.shine = Linear(t, {{0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.42f)}, {1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)}});
        if (FAILED(t->CreateSolidColorBrush(kInk, &c.solid)) || !c.panel || !c.rainbow || !c.shine) {
            c = Canvas{};
            return false;
        }
    }
    if (c.textScale != scale) {
        c.label.Reset();
        c.bold.Reset();
        const auto format = [&](float size, DWRITE_FONT_WEIGHT weight, ComPtr<IDWriteTextFormat>& out) {
            if (FAILED(f.write->CreateTextFormat(L"Segoe UI Variable Text", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                                 DWRITE_FONT_STRETCH_NORMAL, size * scale, UiLocaleName().c_str(), &out))) return false;
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            return true;
        };
        if (!format(9.5f, DWRITE_FONT_WEIGHT_NORMAL, c.label) || !format(10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, c.bold)) return false;
        c.textScale = scale;
    }
    return true;
}

// Centered single-line text clipped to the box.
void Text(Canvas& c, IDWriteTextFormat* format, const std::wstring& text, const D2D1_RECT_F& box, D2D1_COLOR_F color) {
    format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    c.solid->SetColor(color);
    c.target->DrawText(text.c_str(), static_cast<UINT32>(text.size()), format, box, c.solid.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// Translucent cone in front of the listener, the field of view.
ComPtr<ID2D1PathGeometry> ViewCone(D2D1_POINT_2F head, float yaw, float reach) {
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(Shared().d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return nullptr;
    const float half = kViewHalfAngleDeg * maximus_room::kPi / 180.0f;
    const auto at = [&](float angle) { return D2D1::Point2F(head.x + reach * std::sin(angle), head.y - reach * std::cos(angle)); };
    sink->BeginFigure(head, D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(at(yaw - half));
    sink->AddArc(D2D1::ArcSegment(at(yaw + half), D2D1::SizeF(reach, reach), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                  D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    return SUCCEEDED(sink->Close()) ? path : nullptr;
}

// Angles in ViewCone are yaw (0 = up on screen, clockwise); in Wave they are the usual screen angle from the x axis.
// Open arc centered on `direction` (a unit vector), `radius` pixels from `middle`: one "sound wave" of a speaker.
ComPtr<ID2D1PathGeometry> Wave(D2D1_POINT_2F middle, D2D1_POINT_2F direction, float radius, float halfAngle) {
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(Shared().d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return nullptr;
    const float base = std::atan2(direction.y, direction.x);
    const auto at = [&](float angle) { return D2D1::Point2F(middle.x + radius * std::cos(angle), middle.y + radius * std::sin(angle)); };
    sink->BeginFigure(at(base - halfAngle), D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc(D2D1::ArcSegment(at(base + halfAngle), D2D1::SizeF(radius, radius), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                  D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    return SUCCEEDED(sink->Close()) ? path : nullptr;
}

// Filled triangle, used for the nose of the listener icon.
ComPtr<ID2D1PathGeometry> Triangle(D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_POINT_2F c) {
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(Shared().d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return nullptr;
    sink->BeginFigure(a, D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(b);
    sink->AddLine(c);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    return SUCCEEDED(sink->Close()) ? path : nullptr;
}

// Distance from the center of a box to its edge along a unit direction.
float BoxReach(D2D1_POINT_2F direction, float halfWidth, float halfHeight) {
    const float across = std::fabs(direction.x) / halfWidth, down = std::fabs(direction.y) / halfHeight;
    return 1.0f / std::max(std::max(across, down), 0.001f);
}

// Paints the plan back to front inside an open BeginDraw: panel, room floor and grid, front wall, speaker lines,
// drag halo, listener (cone, handle, head), speakers, then the hover and keyboard focus rings. Plan coordinates are
// metres from the front-left corner, converted to pixels through re::Plan; width and height are in pixels.
void Draw(HWND window, View& view, float width, float height) {
    Canvas& c = view.canvas;
    auto* t = c.target.Get();
    auto* brush = c.solid.Get();
    const auto& f = Shared();
    const float s = ScaleOf(window);
    const bool enabled = IsWindowEnabled(window) != FALSE;
    const bool focused = GetFocus() == window;
    const Palette p = PaletteFor(enabled);
    const MaximusRoom& room = view.room;
    const re::Plan plan = re::FitPlan(room, width, height, kInset * s);
    const auto pixel = [&](const float* position) {
        const re::PointF q = plan.ToPixel(position[0], position[1]);
        return D2D1::Point2F(q.x, q.y);
    };

    // Panel background: rainbow outline fades when disabled; high contrast uses plain system colors.
    const auto panel = D2D1::RoundedRect(D2D1::RectF(s * 0.5f, s * 0.5f, width - s * 0.5f, height - s * 0.5f), 8 * s, 8 * s);
    if (p.contrast) {
        brush->SetColor(p.background);
        t->FillRoundedRectangle(panel, brush);
        brush->SetColor(p.edge);
        t->DrawRoundedRectangle(panel, brush, s);
    } else {
        c.panel->SetStartPoint({0, 0});
        c.panel->SetEndPoint({0, height});
        t->FillRoundedRectangle(panel, c.panel.Get());
        c.rainbow->SetStartPoint({0, 0});
        c.rainbow->SetEndPoint({width, 0});
        c.rainbow->SetOpacity(enabled ? 0.55f : 0.25f);
        t->DrawRoundedRectangle(panel, c.rainbow.Get(), s);
    }

    // Room outline and meter grid; grid lines sit on half pixels (floor plus 0.5) to stay sharp at 1 px width.
    const D2D1_RECT_F walls = D2D1::RectF(plan.left, plan.top, plan.right(), plan.bottom());
    brush->SetColor(p.roomFill);
    t->FillRectangle(walls, brush);
    if (const float step = re::GridStep(plan.scale); step > 0.0f && p.grid.a > 0.0f) {
        brush->SetColor(p.grid);
        for (float x = step; x < room.width_m - 0.01f; x += step) {
            const float line = std::floor(plan.left + x * plan.scale) + 0.5f;
            t->DrawLine({line, walls.top}, {line, walls.bottom}, brush, 1.0f);
        }
        for (float y = step; y < room.depth_m - 0.01f; y += step) {
            const float line = std::floor(plan.top + y * plan.scale) + 0.5f;
            t->DrawLine({walls.left, line}, {walls.right, line}, brush, 1.0f);
        }
    }
    brush->SetColor(p.wall);
    t->DrawRectangle(walls, brush, 2 * s);
    // The thick top edge is the front wall (the direction a yaw of 0 looks at), labelled just above the room.
    brush->SetColor(p.front);
    t->DrawLine({walls.left, walls.top}, {walls.right, walls.top}, brush, 4 * s, f.round.Get());
    Text(c, c.label.Get(), Tr(L"Front"), D2D1::RectF(walls.left, walls.top - 17 * s, walls.right, walls.top - 3 * s), p.front);

    // Dashed lines from the listener to each speaker; speakers[] holds their pixel centers.
    const D2D1_POINT_2F head = pixel(room.listener_m);
    D2D1_POINT_2F speakers[MAXIMUS_ROOM_MAX_SPEAKERS]{};
    for (uint32_t i = 0; i < view.layout.speaker_count; ++i) speakers[i] = pixel(view.layout.speaker_m[i]);
    for (uint32_t i = 0; i < view.layout.speaker_count; ++i) {
        brush->SetColor(p.line);
        t->DrawLine(head, speakers[i], brush, 1.0f * s, f.dash.Get());
    }

    // active = item shown highlighted (dragged, else hovered). While dragging, a soft radial halo marks the item.
    const int active = view.drag >= 0 ? view.drag : view.hot;
    const auto center = [&](int item) { return item == re::kLayoutListener ? head : speakers[item]; };
    if (view.drag >= 0 && view.drag != re::kLayoutTurnHandle && !p.contrast) {
        const D2D1_POINT_2F middle = center(view.drag);
        const D2D1_COLOR_F hue = view.drag == re::kLayoutListener ? kPink : kCyan;
        const D2D1_GRADIENT_STOP stops[] = {{0.0f, Alpha(hue, 0.5f)}, {1.0f, Alpha(hue, 0.0f)}};
        ComPtr<ID2D1GradientStopCollection> collection;
        ComPtr<ID2D1RadialGradientBrush> halo;
        if (SUCCEEDED(t->CreateGradientStopCollection(stops, 2, &collection)) &&
            SUCCEEDED(t->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(middle, {0, 0}, 26 * s, 26 * s),
                                                   collection.Get(), &halo)))
            t->FillEllipse(D2D1::Ellipse(middle, 26 * s, 26 * s), halo.Get());
    }

    // Listener: yaw is 0 toward the top of the screen, clockwise positive, hence sin for x and minus cos for y. tip is
    // the direction handle at the end of the line of sight.
    const float yaw = room.listener_yaw_deg * maximus_room::kPi / 180.0f;
    const float reach = kTurnLength * s;
    const D2D1_POINT_2F tip{head.x + reach * std::sin(yaw), head.y - reach * std::cos(yaw)};
    if (p.view.a > 0.0f)
        if (auto cone = ViewCone(head, yaw, reach)) {
            brush->SetColor(p.view);
            t->FillGeometry(cone.Get(), brush);
        }
    brush->SetColor(p.listener);
    t->DrawLine(head, tip, brush, (p.contrast ? 3.0f : 2.0f) * s, f.round.Get());
    // Top view of the listener, turned like the line of sight: shoulders, ears, nose and head.
    const float headRadius = kHeadRadius * s;
    t->SetTransform(D2D1::Matrix3x2F::Rotation(room.listener_yaw_deg, head));
    const auto shoulders = D2D1::RoundedRect(D2D1::RectF(head.x - 1.55f * headRadius, head.y + 0.15f * headRadius,
                                                         head.x + 1.55f * headRadius, head.y + 1.6f * headRadius),
                                             0.75f * headRadius, 0.75f * headRadius);
    brush->SetColor(p.contrast ? p.listener : Lerp(p.listener, kDark, 0.30f));
    t->FillRoundedRectangle(shoulders, brush);
    brush->SetColor(p.listenerEdge);
    t->DrawRoundedRectangle(shoulders, brush, 1.0f * s);
    for (const float side : {-1.0f, 1.0f}) {
        const auto ear = D2D1::Ellipse(D2D1::Point2F(head.x + side * headRadius, head.y), 0.3f * headRadius, 0.45f * headRadius);
        brush->SetColor(p.listener);
        t->FillEllipse(ear, brush);
        brush->SetColor(p.listenerEdge);
        t->DrawEllipse(ear, brush, 1.0f * s);
    }
    if (auto nose = Triangle({head.x, head.y - 1.6f * headRadius}, {head.x - 0.42f * headRadius, head.y - 0.8f * headRadius},
                             {head.x + 0.42f * headRadius, head.y - 0.8f * headRadius})) {
        brush->SetColor(p.listener);
        t->FillGeometry(nose.Get(), brush);
        brush->SetColor(p.listenerEdge);
        t->DrawGeometry(nose.Get(), brush, 1.0f * s);
    }
    brush->SetColor(p.listener);
    t->FillEllipse(D2D1::Ellipse(head, headRadius, headRadius), brush);
    brush->SetColor(p.listenerEdge);
    t->DrawEllipse(D2D1::Ellipse(head, headRadius, headRadius), brush, 1.4f * s);
    // Back to the unrotated frame, then the handle at the tip of the line of sight (a little larger when active).
    t->SetTransform(D2D1::Matrix3x2F::Identity());
    const float handleRadius = (active == re::kLayoutTurnHandle ? 5.5f : 4.5f) * s;
    brush->SetColor(p.listener);
    t->FillEllipse(D2D1::Ellipse(tip, handleRadius, handleRadius), brush);
    brush->SetColor(p.listenerEdge);
    t->DrawEllipse(D2D1::Ellipse(tip, handleRadius, handleRadius), brush, 1.4f * s);

    // box: the speaker cabinet rectangle grown by `grow` pixels (also used for the hover and focus rings).
    const auto box = [&](D2D1_POINT_2F middle, float grow) {
        return D2D1::RoundedRect(D2D1::RectF(middle.x - kSpeakerHalfWidth * s - grow, middle.y - kSpeakerHalfHeight * s - grow,
                                             middle.x + kSpeakerHalfWidth * s + grow, middle.y + kSpeakerHalfHeight * s + grow),
                                 3 * s + grow, 3 * s + grow);
    };
    for (uint32_t i = 0; i < view.layout.speaker_count; ++i) {
        const auto shape = box(speakers[i], 0.0f);
        // Two sound waves toward the listener show where each speaker points; the cabinet stays upright for its label.
        const float toDx = head.x - speakers[i].x, toDy = head.y - speakers[i].y;
        const float distance = std::hypot(toDx, toDy);
        const D2D1_POINT_2F direction = distance > 0.5f ? D2D1::Point2F(toDx / distance, toDy / distance) : D2D1::Point2F(0.0f, 1.0f);
        const float reachOut = BoxReach(direction, kSpeakerHalfWidth * s, kSpeakerHalfHeight * s);
        for (int wave = 0; wave < 2 && distance > reachOut + 12.0f * s; ++wave) {
            if (auto arc = Wave(speakers[i], direction, reachOut + (4.0f + 4.0f * wave) * s, 0.55f - 0.1f * wave)) {
                brush->SetColor(p.contrast ? p.speakerEdge : Alpha(p.speaker, wave == 0 ? 0.95f : 0.5f));
                t->DrawGeometry(arc.Get(), brush, 1.5f * s, f.round.Get());
            }
        }
        brush->SetColor(p.speaker);
        t->FillRoundedRectangle(shape, brush);
        if (!p.contrast && enabled) {
            c.shine->SetStartPoint({0, shape.rect.top});
            c.shine->SetEndPoint({0, shape.rect.bottom});
            t->FillRoundedRectangle(shape, c.shine.Get());
        }
        brush->SetColor(p.speakerEdge);
        t->DrawRoundedRectangle(shape, brush, 1.4f * s);
        Text(c, c.bold.Get(), SpeakerMarker(view.layout, i), shape.rect, p.speakerInk);
    }

    // Rings: solid for hover or drag, dashed for the keyboard focus (only while the control owns the focus).
    const auto ring = [&](int item, float grow, D2D1_COLOR_F color, float stroke, ID2D1StrokeStyle* style) {
        brush->SetColor(color);
        if (item == re::kLayoutTurnHandle) t->DrawEllipse(D2D1::Ellipse(tip, handleRadius + grow, handleRadius + grow), brush, stroke, style);
        else if (item == re::kLayoutListener) t->DrawEllipse(D2D1::Ellipse(head, headRadius + grow, headRadius + grow), brush, stroke, style);
        else t->DrawRoundedRectangle(box(speakers[item], grow), brush, stroke, style);
    };
    if (active >= 0 && enabled) ring(active, 3 * s, p.contrast ? p.focus : Alpha(kInk, 0.6f), (p.contrast ? 2.0f : 1.2f) * s, nullptr);
    if (focused && enabled) ring(view.focus, 5 * s, p.focus, (p.contrast ? 2.0f : 1.0f) * s, f.dash.Get());
}

// Tab order position of the focused item: speakers first, the listener last (ordinal = speaker count).
int FocusOrdinal(const View& view) {
    return view.focus == re::kLayoutListener ? static_cast<int>(view.layout.speaker_count) : view.focus;
}

// Inverse of FocusOrdinal.
int FocusItem(const View& view, int ordinal) {
    return ordinal == static_cast<int>(view.layout.speaker_count) ? re::kLayoutListener : ordinal;
}

// Double buffer: parent background (studio gradient) aligned to the control, then antialiased Direct2D rendering.
void Paint(HWND window, View& view, HDC target) {
    RECT client{};
    GetClientRect(window, &client);
    if (client.right <= 0 || client.bottom <= 0) return;
    HDC dc = CreateCompatibleDC(target);
    HBITMAP bitmap = dc ? CreateCompatibleBitmap(target, client.right, client.bottom) : nullptr;
    if (!bitmap) {
        if (dc) DeleteDC(dc);
        return;
    }
    HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
    if (auto parentBrush = reinterpret_cast<HBRUSH>(SendMessageW(GetParent(window), WM_CTLCOLORSTATIC,
                                                                 reinterpret_cast<WPARAM>(dc), reinterpret_cast<LPARAM>(window))))
        FillRect(dc, &client, parentBrush);
    else FillRect(dc, &client, GetSysColorBrush(COLOR_BTNFACE));
    Canvas& c = view.canvas;
    if (EnsureCanvas(c, ScaleOf(window)) && SUCCEEDED(c.target->BindDC(dc, &client))) {
        c.target->BeginDraw();
        Draw(window, view, static_cast<float>(client.right), static_cast<float>(client.bottom));
        if (c.target->EndDraw() == D2DERR_RECREATE_TARGET) c = Canvas{};
    }
    BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(dc);
}

// Window procedure, in two stages: the first switch handles lifecycle, paint, focus and the ROOMM_* messages (these
// tolerate a missing View); the second handles mouse and keyboard input once a View is known to exist.
LRESULT CALLBACK RoomEditorProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    View* view = ViewOf(window);
    switch (message) {
    // The View is allocated before WM_CREATE so that every later message can reach it; the factories are shared and
    // freed with the last view.
    case WM_NCCREATE:
        view = new (std::nothrow) View;
        if (!view) return FALSE;
        ++Shared().views;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(view));
        break;
    case WM_CREATE:
        if (view) UpdateName(window, *view, false);
        AddHelp(window);
        break;
    case WM_NCDESTROY:
        if (view) {
            delete view; // view resources must go before the factories that created them
            view = nullptr;
            if (--Shared().views == 0) Shared() = Factories{};
        }
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        break;
    case WM_GETDLGCODE: {
        LRESULT code = DLGC_WANTARROWS | DLGC_WANTCHARS;
        // Tab moves through each speaker and the listener; Shift+Tab leaves at the first one.
        const auto* key = reinterpret_cast<const MSG*>(lParam);
        if (view && key && key->message == WM_KEYDOWN && key->wParam == VK_TAB) {
            const int next = FocusOrdinal(*view) + (GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
            if (next >= 0 && next <= static_cast<int>(view->layout.speaker_count)) code |= DLGC_WANTTAB;
        }
        return code;
    }
    // The whole client area is painted double buffered, so the background erase is skipped to avoid flicker.
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window, &ps);
        if (view) Paint(window, *view, dc);
        EndPaint(window, &ps);
        return 0;
    }
    case WM_SETFOCUS:
        if (view) UpdateName(window, *view, true);
        InvalidateRect(window, nullptr, FALSE);
        break;
    // Anything that changes colors, size or focus look only needs a repaint.
    case WM_SIZE:
    case WM_KILLFOCUS:
    case WM_ENABLE:
    case WM_SYSCOLORCHANGE:
    case WM_SETTINGCHANGE:
    case WM_DPICHANGED_AFTERPARENT:
        InvalidateRect(window, nullptr, FALSE);
        break;
    // Cursor: hand over the direction handle, four-way arrow over an item, and the dragged item keeps its cursor.
    case WM_SETCURSOR:
        if (view && LOWORD(lParam) == HTCLIENT) {
            POINT cursor{};
            GetCursorPos(&cursor);
            ScreenToClient(window, &cursor);
            const int target = view->drag >= 0 ? view->drag : PickAt(window, *view, cursor.x, cursor.y);
            SetCursor(LoadCursorW(nullptr, target == re::kLayoutTurnHandle ? IDC_HAND : target >= 0 ? IDC_SIZEALL : IDC_ARROW));
            return TRUE;
        }
        break;
    // ROOMM_SETROOM / ROOMM_GETROOM / ROOMM_SETLAYOUT / ROOMM_GETLAYOUT: the parent pushes data in (sanitized, no
    // notification back) and reads the displayed room or layout out.
    case ROOMM_SETROOM: {
        const auto* room = reinterpret_cast<const MaximusRoom*>(lParam);
        if (!view || !room) return FALSE;
        view->room = *room;
        maximus_room::Sanitize(view->room);
        maximus_room_layout::Sanitize(view->layout, view->room);
        view->hot = -1;
        UpdateName(window, *view, false);
        InvalidateRect(window, nullptr, FALSE);
        return TRUE;
    }
    case ROOMM_GETROOM: {
        auto* room = reinterpret_cast<MaximusRoom*>(lParam);
        if (!view || !room) return FALSE;
        *room = view->room;
        return TRUE;
    }
    case ROOMM_SETLAYOUT: {
        const auto* layout = reinterpret_cast<const MaximusRoomLayout*>(lParam);
        if (!view || !layout) return FALSE;
        view->layout = *layout;
        maximus_room_layout::Sanitize(view->layout, view->room);
        if (view->focus != re::kLayoutListener && view->focus >= static_cast<int>(view->layout.speaker_count)) view->focus = 0;
        view->hot = -1;
        UpdateName(window, *view, false);
        InvalidateRect(window, nullptr, FALSE);
        return TRUE;
    }
    case ROOMM_GETLAYOUT: {
        auto* layout = reinterpret_cast<MaximusRoomLayout*>(lParam);
        if (!view || !layout) return FALSE;
        *layout = view->layout;
        return TRUE;
    }
    default:
        break;
    }
    if (!view) return DefWindowProcW(window, message, wParam, lParam);
    switch (message) {
    // Press: pick an item (or the direction handle) and start a drag with the mouse captured. grab keeps the offset
    // between the click and the item center so the item does not jump under the pointer.
    case WM_LBUTTONDOWN: {
        const int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
        const int target = PickAt(window, *view, x, y);
        if (target >= 0 && target != re::kLayoutTurnHandle) view->focus = target;
        SetFocus(window);
        if (target < 0) return 0;
        view->drag = target;
        view->moved = false;
        if (target != re::kLayoutTurnHandle) {
            const float* position = re::LayoutPosition(view->room, view->layout, target);
            const re::PointF middle = PlanOf(window, *view).ToPixel(position[0], position[1]);
            view->grab = {middle.x - x, middle.y - y};
        }
        SetCapture(window);
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    }
    // Move: drag if a button is held, otherwise track hover. TME_LEAVE asks Windows for one WM_MOUSELEAVE.
    case WM_MOUSEMOVE: {
        const int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
        if (view->drag >= 0) {
            DragTo(window, *view, x, y, GetKeyState(VK_SHIFT) < 0);
            return 0;
        }
        if (!view->tracking) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
            view->tracking = TrackMouseEvent(&track) != FALSE;
        }
        const int hot = PickAt(window, *view, x, y);
        if (hot != view->hot) {
            view->hot = hot;
            InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        view->tracking = false;
        view->hot = -1;
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP:
        if (GetCapture() == window) ReleaseCapture();
        return 0;
    // The drag ends here whatever took the capture away (button release, Alt+Tab, a dialog), so state never sticks.
    case WM_CAPTURECHANGED:
        if (view->drag >= 0 && view->moved) UpdateName(window, *view, true);
        view->drag = -1;
        view->moved = false;
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    // Keyboard: arrows move in the plan, Page Up and Down change the height, Q and E turn the listener; Shift = fine,
    // Ctrl = coarse steps; Tab walks speakers then listener and leaves the control at either end.
    case WM_KEYDOWN: {
        const bool shift = GetKeyState(VK_SHIFT) < 0;
        const re::Step step = shift ? re::Step::Fine : GetKeyState(VK_CONTROL) < 0 ? re::Step::Coarse : re::Step::Normal;
        re::Move move = re::Move::Left;
        switch (wParam) {
        case VK_LEFT: move = re::Move::Left; break;
        case VK_RIGHT: move = re::Move::Right; break;
        case VK_UP: move = re::Move::Front; break;
        case VK_DOWN: move = re::Move::Back; break;
        case VK_PRIOR: move = re::Move::Up; break;
        case VK_NEXT: move = re::Move::Down; break;
        case 'Q': move = re::Move::TurnLeft; break;
        case 'E': move = re::Move::TurnRight; break;
        case VK_TAB: {
            const int next = FocusOrdinal(*view) + (shift ? -1 : 1);
            if (next < 0 || next > static_cast<int>(view->layout.speaker_count))
                return DefWindowProcW(window, message, wParam, lParam);
            view->focus = FocusItem(*view, next);
            UpdateName(window, *view, true);
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        }
        default:
            return DefWindowProcW(window, message, wParam, lParam);
        }
        if (view->drag < 0 && re::NudgeLayout(view->room, view->layout, view->focus, move, step))
            Changed(window, *view, true);
        return 0;
    }
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

} // namespace

// Registers kRoomEditorClass once; returns true if it already exists. The paint is fully custom, so no background brush.
bool RegisterRoomEditor(HINSTANCE instance) {
    WNDCLASSEXW wc{sizeof(wc)};
    if (GetClassInfoExW(instance, kRoomEditorClass, &wc)) return true;
    wc = WNDCLASSEXW{sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = RoomEditorProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kRoomEditorClass;
    return RegisterClassExW(&wc) != 0;
}

}
