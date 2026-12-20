#include "StudioCore.h"
#include "../engine/UserEqualizer.h"

#include <d2d1.h>
#include <dwrite.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <new>
#include <numbers>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace maximus_studio {
namespace {

constexpr int kFineStep = 1;    // 0.1 dB (Shift)
constexpr int kCoarseStep = 5;  // 0.5 dB
constexpr int kPageStep = 30;   // 3 dB
constexpr UINT_PTR kMeterTimer = 1;
constexpr UINT kMeterMs = 33;
constexpr UINT kMeterIdleMs = 250; // page hidden or window minimized: capture released
constexpr float kMeterFall = 1.2f; // spectrum fall, in plot heights per second
constexpr float kPeakHold = 0.6f, kPeakFall = 0.5f;
// Half an octave of margin around 20 Hz - 20 kHz so the outermost handles fit.
constexpr double kAxisLowHz = 14.0, kAxisHighHz = 28000.0;
constexpr double kViewDb = static_cast<double>(MAXIMUS_EQ_MAX_DB) + 2.0; // +/-12 dB adjustable, plus room for the handles
// Drawn curve: the engine's filter bank (UserEqBank) evaluated at 96 kHz. Resolved gains give the same response
// at the band centers at any sample rate; only the shape above 16 kHz varies slightly at 44.1/48 kHz.
constexpr double kDisplayRate = 96000.0;
constexpr int kResponsePoints = 256;
constexpr int kSpectrumPoints = 112;

struct Zone { double to; const wchar_t* name; };
constexpr Zone kZones[] = {{60, TrNoop(L"Sub-bass")}, {250, TrNoop(L"Bass")}, {500, TrNoop(L"Low mids")},
                           {2000, TrNoop(L"Mids")},   {6000, TrNoop(L"Presence")}, {20001, TrNoop(L"Brilliance")}};

const wchar_t* ZoneOf(double hz) {
    for (const auto& zone : kZones) if (hz < zone.to) return Tr(zone.name);
    return Tr(kZones[std::size(kZones) - 1].name);
}

struct AxisLabel { double hz; const wchar_t* text; };
constexpr AxisLabel kAxisLabels[] = {{20, L"20"},     {50, L"50"},     {100, L"100"},  {200, L"200"},  {500, L"500"},
                                     {1000, L"1k"},   {2000, L"2k"},   {5000, L"5k"},  {10000, L"10k"}, {20000, L"20k"}};

constexpr D2D1_COLOR_F kPink{1.0f, 0.36f, 0.78f, 1.0f}, kViolet{0.68f, 0.45f, 1.0f, 1.0f}, kCyan{0.30f, 0.86f, 1.0f, 1.0f};
constexpr D2D1_COLOR_F kInk{0.84f, 0.78f, 0.94f, 1.0f}, kMute{0.56f, 0.53f, 0.62f, 1.0f};

D2D1_COLOR_F Lerp(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}
D2D1_COLOR_F Alpha(D2D1_COLOR_F c, float a) { return {c.r, c.g, c.b, a}; }
D2D1_COLOR_F Hue(float t) { // 0 = left of the plot, 1 = right
    t = std::clamp(t, 0.0f, 1.0f);
    return t < 0.5f ? Lerp(kPink, kViolet, t * 2.0f) : Lerp(kViolet, kCyan, t * 2.0f - 1.0f);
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

struct Canvas {
    ComPtr<ID2D1DCRenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> solid;
    ComPtr<ID2D1LinearGradientBrush> panel, spectrum, rainbow;
    ComPtr<IDWriteTextFormat> label, bold;
    float textScale = 0.0f;
};

struct EqView {
    MaximusEqualizer eq = maximus_eq::flat;
    int hot = -1;
    int focus = 0;
    int drag = -1;
    bool tracking = false;
    bool metering = false; // subscribed to the output spectrum (view visible)
    bool live = false;
    std::array<float, MAXIMUS_EQ_MAX_BANDS> level{};
    std::array<float, kSpectrumPoints> spectrum{}, crest{}, hold{};
    std::array<float, kResponsePoints> response{}; // dB, from kAxisLowHz to kAxisHighHz
    MaximusEqualizer responseOf{};
    bool responseReady = false;
    ULONGLONG tick = 0;
    Canvas canvas;
};

struct Layout {
    float s = 1.0f;
    D2D1_RECT_F client{}, plot{};
    float px(float value) const { return value * s; }
    float x(double hz) const {
        const double t = std::log(hz / kAxisLowHz) / std::log(kAxisHighHz / kAxisLowHz);
        return plot.left + static_cast<float>(t) * (plot.right - plot.left);
    }
    float band(int index, int bands) const { return x(maximus_eq::band_hz(index, bands)); }
    float y(double db) const {
        return plot.top + static_cast<float>((kViewDb - db) / (2.0 * kViewDb)) * (plot.bottom - plot.top);
    }
};

EqView* ViewOf(HWND window) { return reinterpret_cast<EqView*>(GetWindowLongPtrW(window, GWLP_USERDATA)); }

Layout Measure(HWND window) {
    Layout l;
    l.s = GetDpiForWindow(window) / 96.0f;
    RECT r{};
    GetClientRect(window, &r);
    l.client = D2D1::RectF(0, 0, static_cast<float>(r.right), static_cast<float>(r.bottom));
    l.plot = D2D1::RectF(l.px(36), l.px(24), std::max(l.px(48), r.right - l.px(12)), std::max(l.px(36), r.bottom - l.px(22)));
    return l;
}

int HitBand(const Layout& l, const EqView& view, int x) {
    if (x < l.plot.left - l.px(12) || x > l.plot.right + l.px(12)) return -1;
    int best = -1;
    float distance = FLT_MAX;
    for (int i = 0; i < view.eq.bands; ++i) {
        const float d = std::abs(x - l.band(i, view.eq.bands));
        if (d < distance) {
            distance = d;
            best = i;
        }
    }
    return best;
}

int TenthsAt(const Layout& l, int y, bool fine) {
    const double h = std::max(1.0f, l.plot.bottom - l.plot.top);
    const double db = kViewDb - (y - l.plot.top) / h * (2.0 * kViewDb);
    int tenths = maximus_eq::to_tenths(db);
    if (!fine) tenths = static_cast<int>(std::lround(tenths / static_cast<double>(kCoarseStep))) * kCoarseStep;
    return std::clamp(tenths, -maximus_eq::kMaxTenths, maximus_eq::kMaxTenths);
}

void Notify(HWND window) {
    SendMessageW(GetParent(window), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(window), EQN_CHANGED),
                 reinterpret_cast<LPARAM>(window));
}

void SetBand(HWND window, EqView& view, int band, int tenths) {
    if (band < 0 || band >= view.eq.bands) return;
    tenths = std::clamp(tenths, -maximus_eq::kMaxTenths, maximus_eq::kMaxTenths);
    view.focus = band;
    if (view.eq.gain_tenths[band] == tenths) {
        InvalidateRect(window, nullptr, FALSE);
        return;
    }
    view.eq.gain_tenths[band] = static_cast<int16_t>(tenths);
    InvalidateRect(window, nullptr, FALSE);
    Notify(window);
}

std::wstring GainText(int tenths) {
    return TrFormat(L"%ls%d.%d dB", tenths > 0 ? L"+" : tenths < 0 ? L"\u2212" : L"", std::abs(tenths) / 10, std::abs(tenths) % 10);
}

std::wstring PreciseHz(double hz) {
    if (hz < 1000) {
        wchar_t text[24]{};
        swprintf_s(text, L"%ld Hz", std::lround(hz));
        return text;
    }
    const long tenths = std::lround(hz / 100);
    return TrFormat(L"%ld.%ld kHz", tenths / 10, tenths % 10);
}

// Engine filter bank response for the displayed shape (even when the equalizer is off), recomputed only
// when a gain changes.
void UpdateResponse(EqView& view) {
    MaximusEqualizer shape = view.eq;
    shape.enabled = 1;
    if (view.responseReady && maximus_eq::words(shape) == maximus_eq::words(view.responseOf)) return;
    view.responseOf = shape;
    view.responseReady = true;
    maximus_dsp::UserEqBank bank;
    bank.configure(kDisplayRate, shape);
    for (int p = 0; p < kResponsePoints; ++p) {
        const double hz = kAxisLowHz * std::pow(kAxisHighHz / kAxisLowHz, static_cast<double>(p) / (kResponsePoints - 1));
        const double w = 2.0 * std::numbers::pi * hz / kDisplayRate;
        const double cw = std::cos(w), sw = std::sin(w), c2w = std::cos(2.0 * w), s2w = std::sin(2.0 * w);
        double db = 0.0;
        for (int i = 0; i < bank.count; ++i) db += bank.channel[0][i].magnitude_db(cw, sw, c2w, s2w);
        view.response[p] = static_cast<float>(std::clamp(db, -kViewDb, kViewDb));
    }
}

// Subscribes to the spectrum while the view is visible; fast rise, slow fall, held peak.
void Meter(HWND window, EqView& view) {
    const bool visible = IsWindowVisible(window) && !IsIconic(GetAncestor(window, GA_ROOT));
    if (visible != view.metering) {
        view.metering = visible;
        if (visible) AcquireSpectrum();
        else ReleaseSpectrum();
        SetTimer(window, kMeterTimer, visible ? kMeterMs : kMeterIdleMs, nullptr);
    }
    const ULONGLONG now = GetTickCount64();
    const float dt = view.tick ? std::min(0.25f, (now - view.tick) / 1000.0f) : 0.0f;
    view.tick = now;
    float bands[MAXIMUS_EQ_MAX_BANDS]{};
    std::array<float, kSpectrumPoints> points{};
    const SpectrumCurve curve{kAxisLowHz, kAxisHighHz, kSpectrumPoints, points.data()};
    view.live = visible && SpectrumBands(view.eq.bands, bands, &curve);
    bool moved = false;
    const auto follow = [&](float& v, float target) {
        const float before = v;
        v = target > v ? v + (target - v) * std::min(1.0f, dt * 25.0f) : std::max(target, v - dt * kMeterFall);
        moved = moved || v != before;
    };
    for (int i = 0; i < view.eq.bands; ++i) follow(view.level[i], bands[i]);
    for (int i = 0; i < kSpectrumPoints; ++i) {
        follow(view.spectrum[i], points[i]);
        float& p = view.crest[i];
        const float peak = p;
        if (view.spectrum[i] >= p) {
            p = view.spectrum[i];
            view.hold[i] = kPeakHold;
        } else if (view.hold[i] > 0) view.hold[i] -= dt;
        else p = std::max(view.spectrum[i], p - dt * kPeakFall);
        moved = moved || p != peak;
    }
    if (visible && moved) InvalidateRect(window, nullptr, FALSE);
}

ComPtr<ID2D1LinearGradientBrush> Linear(ID2D1RenderTarget* t, std::initializer_list<D2D1_GRADIENT_STOP> stops) {
    ComPtr<ID2D1GradientStopCollection> collection;
    ComPtr<ID2D1LinearGradientBrush> brush;
    if (SUCCEEDED(t->CreateGradientStopCollection(stops.begin(), static_cast<UINT32>(stops.size()), &collection)))
        t->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, 0}, {0, 1}), collection.Get(), &brush);
    return brush;
}

bool EnsureCanvas(Canvas& c, float scale) {
    if (!EnsureFactories()) return false;
    auto& f = Shared();
    if (!c.target) {
        const auto properties = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        if (FAILED(f.d2d->CreateDCRenderTarget(&properties, &c.target))) return false;
        auto* t = c.target.Get();
        c.panel = Linear(t, {{0.0f, D2D1::ColorF(0.17f, 0.06f, 0.29f, 0.96f)}, {1.0f, D2D1::ColorF(0.06f, 0.02f, 0.13f, 0.96f)}});
        c.spectrum = Linear(t, {{0.0f, D2D1::ColorF(0.74f, 0.46f, 1.0f, 0.50f)}, {0.6f, D2D1::ColorF(0.42f, 0.56f, 1.0f, 0.20f)},
                                {1.0f, D2D1::ColorF(0.25f, 0.80f, 1.0f, 0.04f)}});
        c.rainbow = Linear(t, {{0.0f, kPink}, {0.5f, kViolet}, {1.0f, kCyan}});
        if (FAILED(t->CreateSolidColorBrush(kInk, &c.solid)) || !c.panel || !c.spectrum || !c.rainbow) {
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
        if (!format(10.5f, DWRITE_FONT_WEIGHT_NORMAL, c.label) || !format(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, c.bold)) return false;
        c.textScale = scale;
    }
    return true;
}

void Text(Canvas& c, IDWriteTextFormat* format, const std::wstring& text, const D2D1_RECT_F& box, D2D1_COLOR_F color,
          DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_CENTER) {
    format->SetTextAlignment(align);
    c.solid->SetColor(color);
    c.target->DrawText(text.c_str(), static_cast<UINT32>(text.size()), format, box, c.solid.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float TextWidth(IDWriteTextFormat* format, const std::wstring& text) {
    ComPtr<IDWriteTextLayout> layout;
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(Shared().write->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format, 4096.0f, 256.0f, &layout)) ||
        FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return metrics.widthIncludingTrailingWhitespace;
}

// Smooth curve (Catmull-Rom converted to Bezier) through `points`, closed along `base` when given.
ComPtr<ID2D1PathGeometry> SmoothPath(const D2D1_POINT_2F* points, int count, const float* base) {
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (count < 2 || FAILED(Shared().d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return nullptr;
    if (base) {
        sink->BeginFigure({points[0].x, *base}, D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(points[0]);
    } else {
        sink->BeginFigure(points[0], D2D1_FIGURE_BEGIN_HOLLOW);
    }
    const auto at = [&](int i) { return points[std::clamp(i, 0, count - 1)]; };
    for (int i = 0; i + 1 < count; ++i) {
        const auto p0 = at(i - 1), p1 = at(i), p2 = at(i + 1), p3 = at(i + 2);
        sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(p1.x + (p2.x - p0.x) / 6, p1.y + (p2.y - p0.y) / 6),
                                            D2D1::Point2F(p2.x - (p3.x - p1.x) / 6, p2.y - (p3.y - p1.y) / 6), p2));
    }
    if (base) sink->AddLine({points[count - 1].x, *base});
    sink->EndFigure(base ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    return SUCCEEDED(sink->Close()) ? path : nullptr;
}

ComPtr<ID2D1PathGeometry> ResponsePath(const Layout& l, const EqView& view, bool closed) {
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(Shared().d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return nullptr;
    std::array<D2D1_POINT_2F, kResponsePoints> points{};
    const float width = l.plot.right - l.plot.left;
    for (int p = 0; p < kResponsePoints; ++p)
        points[p] = {l.plot.left + width * p / (kResponsePoints - 1), l.y(view.response[p])};
    const float zero = l.y(0);
    if (closed) {
        sink->BeginFigure({points[0].x, zero}, D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLines(points.data(), kResponsePoints);
        sink->AddLine({points[kResponsePoints - 1].x, zero});
    } else {
        sink->BeginFigure(points[0], D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLines(points.data() + 1, kResponsePoints - 1);
    }
    sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    return SUCCEEDED(sink->Close()) ? path : nullptr;
}

void Draw(HWND window, EqView& view, const Layout& l) {
    Canvas& c = view.canvas;
    auto* t = c.target.Get();
    auto* brush = c.solid.Get();
    const auto& f = Shared();
    const bool enabled = view.eq.enabled != 0 && IsWindowEnabled(window);
    const bool focused = GetFocus() == window;
    const int n = view.eq.bands;
    const auto tint = [enabled](D2D1_COLOR_F color) { return enabled ? color : Alpha(Lerp(color, kMute, 0.78f), color.a); };
    const auto fill = [&](const D2D1_RECT_F& r, D2D1_COLOR_F color) {
        brush->SetColor(color);
        t->FillRectangle(r, brush);
    };
    const auto line = [&](D2D1_POINT_2F a, D2D1_POINT_2F b, D2D1_COLOR_F color, float width, ID2D1StrokeStyle* style = nullptr) {
        brush->SetColor(color);
        t->DrawLine(a, b, brush, width, style);
    };
    const float w = l.plot.right - l.plot.left, h = l.plot.bottom - l.plot.top, zero = l.y(0);
    const float pitch = n > 1 ? l.band(1, n) - l.band(0, n) : w;

    const auto panel = D2D1::RoundedRect(D2D1::RectF(l.px(0.5f), l.px(0.5f), l.client.right - l.px(0.5f), l.client.bottom - l.px(0.5f)),
                                         l.px(12), l.px(12));
    c.panel->SetStartPoint({0, 0});
    c.panel->SetEndPoint({0, l.client.bottom});
    t->FillRoundedRectangle(panel, c.panel.Get());
    c.rainbow->SetStartPoint({0, 0});
    c.rainbow->SetEndPoint({l.client.right, 0});
    c.rainbow->SetOpacity(enabled ? 0.55f : 0.25f);
    t->DrawRoundedRectangle(panel, c.rainbow.Get(), l.px(1));
    brush->SetColor(D2D1::ColorF(0, 0, 0, 0.28f));
    t->FillRoundedRectangle(D2D1::RoundedRect(l.plot, l.px(6), l.px(6)), brush);

    for (int db = MAXIMUS_EQ_MAX_DB; db >= -MAXIMUS_EQ_MAX_DB; db -= 6) {
        wchar_t text[8]{};
        swprintf_s(text, L"%s%d", db > 0 ? L"+" : db < 0 ? L"\u2212" : L"", std::abs(db));
        const float y = l.y(db);
        Text(c, c.label.Get(), text, D2D1::RectF(0, y - l.px(8), l.plot.left - l.px(7), y + l.px(8)),
             Alpha(kInk, db ? 0.62f : 0.9f), DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    for (const auto& label : kAxisLabels) {
        const float x = l.x(label.hz);
        Text(c, c.label.Get(), label.text, D2D1::RectF(x - l.px(20), l.plot.bottom + l.px(3), x + l.px(20), l.plot.bottom + l.px(19)),
             Alpha(kInk, 0.62f));
    }

    t->PushAxisAlignedClip(l.plot, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (size_t z = 1; z < std::size(kZones); z += 2)
        fill(D2D1::RectF(l.x(kZones[z - 1].to), l.plot.top, z + 1 < std::size(kZones) ? l.x(kZones[z].to) : l.plot.right, l.plot.bottom),
             D2D1::ColorF(1, 1, 1, 0.028f));
    for (double decade = 10; decade <= 10000; decade *= 10) {
        for (int m = 1; m <= 9; ++m) {
            const double hz = decade * m;
            if (hz < kAxisLowHz || hz > kAxisHighHz) continue;
            const float x = std::floor(l.x(hz)) + 0.5f;
            line({x, l.plot.top}, {x, l.plot.bottom}, D2D1::ColorF(1, 1, 1, m == 1 ? 0.13f : 0.045f), 1.0f);
        }
    }
    for (int db = -MAXIMUS_EQ_MAX_DB; db <= MAXIMUS_EQ_MAX_DB; db += 3) {
        const float y = std::floor(l.y(db)) + 0.5f;
        const float alpha = db == 0 ? 0.32f : db % 6 == 0 ? 0.11f : 0.045f;
        line({l.plot.left, y}, {l.plot.right, y}, D2D1::ColorF(1, 1, 1, alpha), db == 0 ? l.px(1.2f) : 1.0f);
    }

    if (std::any_of(view.crest.begin(), view.crest.end(), [](float v) { return v > 0.0f; })) {
        std::array<D2D1_POINT_2F, kSpectrumPoints> body{}, crest{};
        for (int p = 0; p < kSpectrumPoints; ++p) {
            const float x = l.plot.left + w * p / (kSpectrumPoints - 1);
            body[p] = {x, l.plot.bottom - view.spectrum[p] * h * 0.94f};
            crest[p] = {x, l.plot.bottom - view.crest[p] * h * 0.94f};
        }
        c.spectrum->SetStartPoint({0, l.plot.top});
        c.spectrum->SetEndPoint({0, l.plot.bottom});
        c.spectrum->SetOpacity(enabled ? 1.0f : 0.55f);
        if (auto area = SmoothPath(body.data(), kSpectrumPoints, &l.plot.bottom)) t->FillGeometry(area.Get(), c.spectrum.Get());
        if (auto top = SmoothPath(crest.data(), kSpectrumPoints, nullptr)) {
            brush->SetColor(D2D1::ColorF(0.86f, 0.80f, 1.0f, 0.28f));
            t->DrawGeometry(top.Get(), brush, 1.0f, f.round.Get());
        }
    }

    const int active = view.drag >= 0 ? view.drag : view.hot >= 0 ? view.hot : focused ? view.focus : -1;
    if (active >= 0) {
        const float x = l.band(active, n);
        const D2D1_COLOR_F hue = tint(Hue((x - l.plot.left) / w));
        auto spot = Linear(t, {{0.0f, Alpha(hue, 0.0f)}, {0.5f, Alpha(hue, 0.16f)}, {1.0f, Alpha(hue, 0.0f)}});
        if (spot) {
            spot->SetStartPoint({x - pitch / 2, 0});
            spot->SetEndPoint({x + pitch / 2, 0});
            t->FillRectangle(D2D1::RectF(x - pitch / 2, l.plot.top, x + pitch / 2, l.plot.bottom), spot.Get());
        }
        line({x, l.plot.top}, {x, l.plot.bottom}, Alpha(hue, 0.35f), 1.0f, f.dash.Get());
    }

    UpdateResponse(view);
    c.rainbow->SetStartPoint({l.plot.left, 0});
    c.rainbow->SetEndPoint({l.plot.right, 0});
    if (auto area = ResponsePath(l, view, true)) {
        if (enabled) {
            c.rainbow->SetOpacity(0.20f);
            t->FillGeometry(area.Get(), c.rainbow.Get());
        } else {
            brush->SetColor(Alpha(kMute, 0.14f));
            t->FillGeometry(area.Get(), brush);
        }
    }
    if (auto curve = ResponsePath(l, view, false)) {
        if (enabled) {
            for (const auto& [width, opacity] : {std::pair{9.0f, 0.10f}, std::pair{5.0f, 0.20f}, std::pair{2.2f, 1.0f}}) {
                c.rainbow->SetOpacity(opacity);
                t->DrawGeometry(curve.Get(), c.rainbow.Get(), l.px(width), f.round.Get());
            }
        } else {
            brush->SetColor(Alpha(kMute, 0.9f));
            t->DrawGeometry(curve.Get(), brush, l.px(1.6f), f.dash.Get());
        }
    }

    const float radius = std::clamp(pitch * 0.30f, l.px(4.5f), l.px(7.0f));
    for (int i = 0; i < n; ++i) {
        const float x = l.band(i, n), y = l.y(view.eq.gain_tenths[i] / 10.0);
        if (std::abs(y - zero) > 0.5f) line({x, zero}, {x, y}, tint(Alpha(Hue((x - l.plot.left) / w), 0.55f)), l.px(2.0f), f.round.Get());
    }
    for (int i = 0; i < n; ++i) {
        const float x = l.band(i, n), y = l.y(view.eq.gain_tenths[i] / 10.0);
        const D2D1_COLOR_F hue = tint(Hue((x - l.plot.left) / w));
        const bool lit = i == active;
        const float r = lit ? radius * 1.25f : radius;
        if (lit) {
            const D2D1_GRADIENT_STOP stops[] = {{0.0f, Alpha(hue, 0.55f)}, {1.0f, Alpha(hue, 0.0f)}};
            ComPtr<ID2D1GradientStopCollection> collection;
            ComPtr<ID2D1RadialGradientBrush> halo;
            if (SUCCEEDED(t->CreateGradientStopCollection(stops, 2, &collection)) &&
                SUCCEEDED(t->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({x, y}, {0, 0}, r * 3, r * 3),
                                                       collection.Get(), &halo)))
                t->FillEllipse(D2D1::Ellipse({x, y}, r * 3, r * 3), halo.Get());
        }
        brush->SetColor(D2D1::ColorF(0, 0, 0, 0.35f));
        t->FillEllipse(D2D1::Ellipse({x, y + l.px(1.5f)}, r + l.px(1), r + l.px(1)), brush);
        brush->SetColor(lit ? Lerp(hue, D2D1::ColorF(1, 1, 1), 0.25f) : hue);
        t->FillEllipse(D2D1::Ellipse({x, y}, r, r), brush);
        brush->SetColor(D2D1::ColorF(1, 1, 1, lit ? 1.0f : 0.85f));
        t->DrawEllipse(D2D1::Ellipse({x, y}, r, r), brush, lit ? l.px(2.0f) : l.px(1.4f));
        if (focused && i == view.focus) {
            brush->SetColor(D2D1::ColorF(1, 1, 1, 0.8f));
            t->DrawEllipse(D2D1::Ellipse({x, y}, r + l.px(4), r + l.px(4)), brush, l.px(1), f.dash.Get());
        }
    }

    if (active >= 0) {
        const std::wstring value = GainText(view.eq.gain_tenths[active]);
        const float x = l.band(active, n), y = l.y(view.eq.gain_tenths[active] / 10.0);
        const float bw = TextWidth(c.bold.Get(), value) + l.px(14), bh = l.px(20);
        const float left = std::clamp(x - bw / 2, l.plot.left + l.px(2), l.plot.right - bw - l.px(2));
        float top = y - radius * 1.25f - l.px(8) - bh;
        if (top < l.plot.top + l.px(2)) top = y + radius * 1.25f + l.px(8);
        const auto bubble = D2D1::RoundedRect(D2D1::RectF(left, top, left + bw, top + bh), bh / 2, bh / 2);
        const D2D1_COLOR_F hue = tint(Hue((x - l.plot.left) / w));
        brush->SetColor(D2D1::ColorF(0.07f, 0.02f, 0.13f, 0.92f));
        t->FillRoundedRectangle(bubble, brush);
        brush->SetColor(hue);
        t->DrawRoundedRectangle(bubble, brush, l.px(1));
        Text(c, c.bold.Get(), value, bubble.rect, D2D1::ColorF(1, 1, 1));
    }
    t->PopAxisAlignedClip();

    const auto header = D2D1::RectF(l.plot.left, l.px(3), l.plot.right, l.plot.top - l.px(3));
    if (active >= 0) {
        const double hz = maximus_eq::band_hz(active, n);
        const std::wstring frequency = PreciseHz(hz), gain = GainText(view.eq.gain_tenths[active]);
        const std::wstring text =
            view.live && view.level[active] > 0.0f
                ? TrFormat(L"Band %d · %ls · %ls: %ls · level −%ld dB", active, frequency.c_str(), ZoneOf(hz), gain.c_str(),
                           std::lround(60.0 * (1.0 - view.level[active])))
                : TrFormat(L"Band %d · %ls · %ls: %ls", active, frequency.c_str(), ZoneOf(hz), gain.c_str());
        Text(c, c.bold.Get(), text, header, D2D1::ColorF(1, 1, 1));
    } else if (!view.eq.enabled) {
        Text(c, c.bold.Get(), Tr(L"Equalizer off: check “Enable” to hear it"), header, Alpha(kInk, 0.85f));
    } else {
        float from = l.plot.left;
        for (size_t z = 0; z < std::size(kZones); ++z) {
            const float to = z + 1 < std::size(kZones) ? l.x(kZones[z].to) : l.plot.right;
            const std::wstring name = Tr(kZones[z].name);
            if (TextWidth(c.label.Get(), name) + l.px(4) <= to - from)
                Text(c, c.label.Get(), name, D2D1::RectF(from, header.top, to, header.bottom), Alpha(kInk, 0.72f));
            from = to;
        }
    }
}

// Double buffer: parent background (studio gradient) aligned to the control, then antialiased Direct2D rendering.
void Paint(HWND window, EqView& view, HDC target) {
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
    const Layout l = Measure(window);
    Canvas& c = view.canvas;
    if (EnsureCanvas(c, l.s) && SUCCEEDED(c.target->BindDC(dc, &client))) {
        c.target->BeginDraw();
        Draw(window, view, l);
        if (c.target->EndDraw() == D2DERR_RECREATE_TARGET) c = Canvas{};
    }
    BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(dc);
}

LRESULT CALLBACK EqualizerProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    EqView* view = ViewOf(window);
    switch (message) {
    case WM_NCCREATE:
        view = new (std::nothrow) EqView;
        if (!view) return FALSE;
        ++Shared().views;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(view));
        break;
    case WM_CREATE:
        SetTimer(window, kMeterTimer, kMeterIdleMs, nullptr);
        break;
    case WM_TIMER:
        if (view && wParam == kMeterTimer) Meter(window, *view);
        return 0;
    case WM_DESTROY:
        KillTimer(window, kMeterTimer);
        if (view && view->metering) ReleaseSpectrum();
        if (view) view->metering = false;
        break;
    case WM_NCDESTROY:
        if (view) {
            delete view; // view resources must go before the factories that created them
            view = nullptr;
            if (--Shared().views == 0) Shared() = Factories{};
        }
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        break;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS;
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window, &ps);
        if (view) Paint(window, *view, dc);
        EndPaint(window, &ps);
        return 0;
    }
    case WM_SIZE:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_ENABLE:
    case WM_DPICHANGED_AFTERPARENT:
        InvalidateRect(window, nullptr, FALSE);
        break;
    case EQM_SETCURVE: {
        const auto* eq = reinterpret_cast<const MaximusEqualizer*>(lParam);
        if (!view || !eq || !maximus_eq::valid(*eq)) return FALSE;
        if (eq->bands != view->eq.bands) view->level = {};
        view->eq = *eq;
        view->focus = std::min(view->focus, eq->bands - 1);
        view->hot = view->drag = -1;
        InvalidateRect(window, nullptr, FALSE);
        return TRUE;
    }
    case EQM_GETCURVE: {
        auto* eq = reinterpret_cast<MaximusEqualizer*>(lParam);
        if (!view || !eq) return FALSE;
        *eq = view->eq;
        return TRUE;
    }
    default:
        break;
    }
    if (!view) return DefWindowProcW(window, message, wParam, lParam);
    const bool fine = GetKeyState(VK_SHIFT) < 0;
    switch (message) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        SetFocus(window);
        const Layout l = Measure(window);
        const int band = HitBand(l, *view, GET_X_LPARAM(lParam));
        if (band < 0) return 0;
        if (message == WM_LBUTTONDBLCLK) {
            SetBand(window, *view, band, 0);
            return 0;
        }
        view->drag = band;
        SetCapture(window);
        SetBand(window, *view, band, TenthsAt(l, GET_Y_LPARAM(lParam), fine));
        return 0;
    }
    case WM_MOUSEMOVE: {
        const Layout l = Measure(window);
        if (view->drag >= 0) {
            SetBand(window, *view, view->drag, TenthsAt(l, GET_Y_LPARAM(lParam), fine));
            return 0;
        }
        if (!view->tracking) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
            view->tracking = TrackMouseEvent(&track) != FALSE;
        }
        const int hot = HitBand(l, *view, GET_X_LPARAM(lParam));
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
    case WM_CAPTURECHANGED:
        view->drag = -1;
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case WM_MOUSEWHEEL: {
        const int band = view->hot >= 0 ? view->hot : view->focus;
        const int notches = GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
        if (notches) SetBand(window, *view, band, view->eq.gain_tenths[band] + notches * (fine ? kFineStep : kCoarseStep));
        return 0;
    }
    case WM_KEYDOWN: {
        const int band = view->focus;
        const int gain = view->eq.gain_tenths[band];
        switch (wParam) {
        case VK_LEFT: view->focus = std::max(0, band - 1); break;
        case VK_RIGHT: view->focus = std::min(view->eq.bands - 1, band + 1); break;
        case VK_HOME: view->focus = 0; break;
        case VK_END: view->focus = view->eq.bands - 1; break;
        case VK_UP: SetBand(window, *view, band, gain + (fine ? kFineStep : kCoarseStep)); return 0;
        case VK_DOWN: SetBand(window, *view, band, gain - (fine ? kFineStep : kCoarseStep)); return 0;
        case VK_PRIOR: SetBand(window, *view, band, gain + kPageStep); return 0;
        case VK_NEXT: SetBand(window, *view, band, gain - kPageStep); return 0;
        case VK_DELETE:
        case VK_BACK:
        case '0':
        case VK_NUMPAD0: SetBand(window, *view, band, 0); return 0;
        default: return DefWindowProcW(window, message, wParam, lParam);
        }
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    }
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

using Shape = double (*)(double hz);
MaximusEqualizer Curve(int bands, Shape shape) {
    MaximusEqualizer eq{0, bands, {}};
    for (int i = 0; i < bands; ++i) eq.gain_tenths[i] = maximus_eq::to_tenths(shape(maximus_eq::band_hz(i, bands)));
    return eq;
}
double Low(double f, double fc, double g) { return g / (1 + (f / fc) * (f / fc)); }
double High(double f, double fc, double g) { return g / (1 + (fc / f) * (fc / f)); }
double Bell(double f, double fc, double g, double octaves) {
    const double d = std::log2(f / fc) / octaves;
    return g * std::exp(-d * d);
}

} // namespace

bool RegisterEqualizerControl(HINSTANCE instance) {
    WNDCLASSEXW wc{sizeof(wc)};
    if (GetClassInfoExW(instance, kEqualizerClass, &wc)) return true;
    wc = WNDCLASSEXW{sizeof(wc)};
    wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = EqualizerProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_SIZENS);
    wc.lpszClassName = kEqualizerClass;
    return RegisterClassExW(&wc) != 0;
}

const std::vector<EqPreset>& EqualizerPresets() {
    static const std::vector<EqPreset> presets = {
        {TrNoop(L"Flat response"), [](int n) { return Curve(n, [](double) { return 0.0; }); }},
        {TrNoop(L"Bass boost"), [](int n) { return Curve(n, [](double f) { return Low(f, 120, 6); }); }},
        {TrNoop(L"Treble boost"), [](int n) { return Curve(n, [](double f) { return High(f, 6000, 5); }); }},
        {TrNoop(L"V (bass and treble)"), [](int n) { return Curve(n, [](double f) { return Low(f, 100, 5) + High(f, 7000, 5) + Bell(f, 800, -2, 1.5); }); }},
        {TrNoop(L"Voice and dialogue"), [](int n) { return Curve(n, [](double f) { return Low(f, 150, -4) + Bell(f, 2500, 4, 1.2) + High(f, 10000, -1); }); }},
        {TrNoop(L"Loudness"), [](int n) { return Curve(n, [](double f) { return Low(f, 80, 6) + High(f, 10000, 4); }); }},
        {TrNoop(L"Rock"), [](int n) { return Curve(n, [](double f) { return Low(f, 90, 4) + Bell(f, 400, -2, 1) + Bell(f, 3000, 2.5, 1) + High(f, 9000, 3); }); }},
        {TrNoop(L"Pop"), [](int n) { return Curve(n, [](double f) { return Low(f, 80, -1) + Bell(f, 250, 2, 1) + Bell(f, 1500, 2.5, 1.2) + High(f, 8000, 1); }); }},
        {TrNoop(L"Jazz"), [](int n) { return Curve(n, [](double f) { return Low(f, 100, 3) + Bell(f, 1000, -1.5, 1.5) + High(f, 8000, 2); }); }},
        {TrNoop(L"Classical"), [](int n) { return Curve(n, [](double f) { return Low(f, 100, 2) + High(f, 8000, 2.5); }); }},
        {TrNoop(L"Electronic / Dance"), [](int n) { return Curve(n, [](double f) { return Low(f, 60, 7) + Bell(f, 600, -2.5, 1.2) + High(f, 10000, 4); }); }},
        {TrNoop(L"Acoustic"), [](int n) { return Curve(n, [](double f) { return Low(f, 120, 2) + Bell(f, 250, 1.5, 1) + Bell(f, 3000, 2, 1) + High(f, 10000, 1.5); }); }},
        {TrNoop(L"Hip-hop"), [](int n) { return Curve(n, [](double f) { return Low(f, 70, 7) + Bell(f, 200, 2, 1) + Bell(f, 1000, -1.5, 1.5) + High(f, 7000, 2); }); }},
        {TrNoop(L"Cinema"), [](int n) { return Curve(n, [](double f) { return Low(f, 60, 5) + Bell(f, 2500, 2.5, 1.2) + High(f, 12000, 2); }); }},
        {TrNoop(L"Night (soft)"), [](int n) { return Curve(n, [](double f) { return Low(f, 80, -4) + Bell(f, 2000, 1.5, 1.5) + High(f, 9000, -3); }); }},
    };
    return presets;
}

} // namespace maximus_studio
