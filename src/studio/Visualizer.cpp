// Loopback capture runs on its own thread, only while a view is shown or the equalizer view asks for it
// (AcquireSpectrum); analysis and Direct2D rendering stay on the tray icon thread, without locking. One hidden window
// owns the only frame timer: it ticks at the cadence the frame governor allows while a view is shown and slowly
// (or not at all) otherwise.
#include "FrameBudget.h"
#include "FullScreenCursor.h"
#include "Karaoke.h"
#include "LyricsPainter.h"
#include "SpectrumAnalysis.h"
#include "StudioCore.h"
#include "resource.h"

#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <new>
#include <optional>
#include <random>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace maximus_studio {
namespace {

using audio::Analyzer;
using audio::BandMeter;
using audio::kBands;
using audio::kHistory;
using audio::kWavePoints;
using audio::Loopback;
using audio::Samples;

constexpr wchar_t kPreviewClass[] = L"MaximusAudio.VisualizerPreview";
constexpr wchar_t kFullClass[] = L"MaximusAudio.Visualizer";
constexpr wchar_t kOverlayClass[] = L"MaximusAudio.VisualizerOverlay";
constexpr wchar_t kClockClass[] = L"MaximusAudio.VisualizerClock";
constexpr wchar_t kOverlayRectValue[] = L"OverlayRect"; // binary RECT, screen pixels
constexpr wchar_t kSettingsKey[] = L"Software\\MaximusAudio\\Visualizer";
constexpr wchar_t kStyleValue[] = L"Style";
constexpr wchar_t kPlacementValue[] = L"Placement";
constexpr UINT_PTR kFrameTimer = 1;
// USER timers run on a 15.6 ms grid: 15 ms gives 60 frames per second, 31 ms gives 30.
constexpr double kFullFrameMs = 15.0, kPreviewFrameMs = 31.0;
constexpr UINT kWatchMs = 250; // views exist but none is shown: the pace at which a return is noticed
constexpr float kIdleGain = 0.35f; // demo level of a picture stand-in: calm movement, not a show
constexpr int kPresentRetries = 3; // failed presents (other than a lost device) before the CPU rasterizer replaces the adapter
constexpr int kPresentGiveUp = 20; // failed presents in a row before a view only tries again every kPresentBackoffMs
constexpr ULONGLONG kPresentBackoffMs = 2000;
constexpr int kOverlayWidth = 480, kOverlayHeight = 270, kOverlayMinWidth = 200, kOverlayMinHeight = 112; // DIP
constexpr int kOverlayEdge = 8;
constexpr float kHintSeconds = 4.0f;
constexpr float kPi = 3.14159265358979f;

constexpr wchar_t kPaletteValue[] = L"Palette";
constexpr float kHueSpeed = 36.0f;
constexpr size_t kStyleCount = static_cast<size_t>(VisualizerStyle::Count);

D2D1_COLOR_F Hsv(float hue, float saturation, float value, float alpha = 1.0f) {
    hue = std::fmod(std::fmod(hue, 360.0f) + 360.0f, 360.0f) / 60.0f;
    const int i = static_cast<int>(hue);
    const float f = hue - i, p = value * (1 - saturation), q = value * (1 - saturation * f), t = value * (1 - saturation * (1 - f));
    const float rgb[6][3] = {{value, t, p}, {q, value, p}, {p, value, t}, {p, q, value}, {t, p, value}, {value, p, q}};
    return D2D1::ColorF(rgb[i % 6][0], rgb[i % 6][1], rgb[i % 6][2], alpha);
}

struct Tint { float h = 0, s = 0, v = 0; }; // hue in degrees; saturation and value 0..1

Tint TintOf(COLORREF color) {
    const float r = GetRValue(color) / 255.0f, g = GetGValue(color) / 255.0f, b = GetBValue(color) / 255.0f;
    const float hi = std::max({r, g, b}), lo = std::min({r, g, b}), d = hi - lo;
    float h = 0.0f;
    if (d > 0.0f) {
        if (hi == r) h = 60.0f * std::fmod((g - b) / d + 6.0f, 6.0f);
        else if (hi == g) h = 60.0f * ((b - r) / d + 2.0f);
        else h = 60.0f * ((r - g) / d + 4.0f);
    }
    return {h, hi > 0.0f ? d / hi : 0.0f, hi};
}

D2D1_COLOR_F ColorOf(const Tint& tint, float alpha = 1.0f) { return Hsv(tint.h, tint.s, tint.v, alpha); }

// Blends along the shortest hue path; a gray (white included) takes the hue of the other color.
Tint Mix(Tint a, Tint b, float f) {
    if (a.s < 0.04f) a.h = b.h;
    if (b.s < 0.04f) b.h = a.h;
    const float d = std::fmod(b.h - a.h + 540.0f, 360.0f) - 180.0f;
    return {a.h + d * f, a.s + (b.s - a.s) * f, a.v + (b.v - a.v) * f};
}

struct Colors {
    std::array<Tint, 3> ramp{};
    Tint accent;
    D2D1_COLOR_F background{};
    Tint tint(float t) const {
        t = std::clamp(t, 0.0f, 1.0f) * 2.0f;
        return t <= 1.0f ? Mix(ramp[0], ramp[1], t) : Mix(ramp[1], ramp[2], t - 1.0f);
    }
    D2D1_COLOR_F at(float t, float alpha = 1.0f) const { return ColorOf(tint(t), alpha); }
    D2D1_COLOR_F highlight(float alpha = 1.0f) const { return ColorOf(accent, alpha); }
};

// shift: hue rotation of the animated colors, applied to the ramp and accent but not to the background.
Colors ColorsOf(const VisualizerPalette& palette, float shift) {
    Colors colors;
    for (size_t i = 0; i < colors.ramp.size(); ++i) {
        colors.ramp[i] = TintOf(palette.colors[i]);
        colors.ramp[i].h += shift;
    }
    colors.accent = TintOf(palette.colors[VisualizerPalette::Accent]);
    colors.accent.h += shift;
    const COLORREF back = palette.colors[VisualizerPalette::Background];
    colors.background = D2D1::ColorF(GetRValue(back) / 255.0f, GetGValue(back) / 255.0f, GetBValue(back) / 255.0f);
    return colors;
}

// Binary registry value; version is the record format.
struct StoredPalette {
    uint32_t version = 1;
    uint32_t colors[VisualizerPalette::SlotCount]{};
    uint32_t animated = 0;
};
static_assert(sizeof(StoredPalette) == 28);

std::wstring PaletteName(VisualizerStyle style) { return kPaletteValue + std::to_wstring(static_cast<int>(style)); }

// Normalized coordinates: x from 0 (left) to 1 (right), y from 0 (base) to 1 (top); size follows the view.
constexpr float kBoltLife = 0.5f;
constexpr float kFlashLife = 0.12f;
constexpr int kJets = 16;
constexpr float kGravity = 2.4f; // water jets: heights per second squared
constexpr size_t kMaxBubbles = 260, kMaxSparks = 200, kMaxNotes = 90, kMaxDrops = 1800, kMaxBolts = 6, kMaxStars = 420,
                 kMaxFireworks = 900;
constexpr float kSparkGravity = 0.32f, kSparkDrag = 1.3f; // fireworks: heights per second squared, 1/s

struct Particle {
    float x = 0, y = 0, vx = 0, vy = 0;
    float size = 0, age = 0, life = 1;
    float angle = 0, spin = 0, phase = 0, limit = 1;
    float tone = 0;
    int kind = 0; // 1: bursting bubble or splash
    int glyph = 0;
    float dx = 0, dy = 0; // displacement from (x, y) in units of the smaller side of the stage, so bursts stay round
};

struct Bolt {
    std::vector<std::vector<D2D1_POINT_2F>> strokes; // trunk first, then branches
    float age = 0, strength = 1;
};

struct Scene {
    VisualizerStyle style = VisualizerStyle::Count;
    std::vector<Particle> particles, spare; // spare: splashes born during one step (kept for its capacity)
    std::vector<Bolt> bolts;
    std::array<float, 16> emit{};
    float slowBass = 0, cooldown = 0, quiet = 0, flash = 0, clock = 0;
    std::minstd_rand random{0x4D415855u};
    float Uniform(float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(random); }
    void Reset(VisualizerStyle next) {
        style = next;
        particles.clear();
        spare.clear();
        bolts.clear();
        emit.fill(0.0f);
        slowBass = cooldown = quiet = flash = clock = 0.0f;
    }
};

float GroupLevel(const Analyzer& a, int group, int groups) {
    const int per = kBands / groups;
    return *std::max_element(a.level.begin() + group * per, a.level.begin() + (group + 1) * per);
}

// Emissions due during dt at `rate` per second; the fractional remainder carries over.
int Due(float& pending, float rate, float dt) {
    pending += rate * dt;
    const int count = static_cast<int>(pending);
    pending -= static_cast<float>(count);
    return count;
}

// Midpoint displacement: offset is `roughness` x length, halved at each level.
std::vector<D2D1_POINT_2F> Jagged(Scene& scene, D2D1_POINT_2F from, D2D1_POINT_2F to, float roughness, int levels) {
    std::vector<D2D1_POINT_2F> points{from, to};
    float offset = roughness * std::hypot(to.x - from.x, to.y - from.y);
    for (int level = 0; level < levels; ++level, offset *= 0.5f) {
        std::vector<D2D1_POINT_2F> next;
        next.reserve(points.size() * 2);
        for (size_t i = 0; i + 1 < points.size(); ++i) {
            const D2D1_POINT_2F p = points[i], q = points[i + 1];
            const float dx = q.x - p.x, dy = q.y - p.y, length = std::max(1e-4f, std::hypot(dx, dy));
            const float shift = scene.Uniform(-offset, offset);
            next.push_back(p);
            next.push_back({(p.x + q.x) / 2 - dy / length * shift, (p.y + q.y) / 2 + dx / length * shift});
        }
        next.push_back(points.back());
        points.swap(next);
    }
    return points;
}

void Strike(Scene& scene, float strength) {
    Bolt bolt{.strength = strength};
    const D2D1_POINT_2F sky{scene.Uniform(0.08f, 0.92f), 1.02f};
    const D2D1_POINT_2F ground{std::clamp(sky.x + scene.Uniform(-0.22f, 0.22f), 0.03f, 0.97f), scene.Uniform(-0.02f, 0.3f)};
    bolt.strokes.push_back(Jagged(scene, sky, ground, 0.16f, 6));
    const int branches = 1 + static_cast<int>(scene.Uniform(0.0f, 2.999f));
    for (int i = 0; i < branches; ++i) {
        const auto& trunk = bolt.strokes.front();
        const D2D1_POINT_2F from = trunk[static_cast<size_t>(scene.Uniform(0.15f, 0.7f) * static_cast<float>(trunk.size() - 1))];
        const D2D1_POINT_2F to{from.x + scene.Uniform(-0.2f, 0.2f), from.y - scene.Uniform(0.12f, 0.35f)};
        bolt.strokes.push_back(Jagged(scene, from, to, 0.18f, 4));
    }
    scene.bolts.push_back(std::move(bolt));
}

// Advances the scene of the current style; other styles are stateless. `share` scales the particle caps (quality).
void Simulate(Scene& scene, const Analyzer& a, VisualizerStyle style, float dt, float share) {
    if (scene.style != style) scene.Reset(style);
    scene.clock += dt;
    auto& list = scene.particles;
    const auto cap = [share](size_t most) { return std::max<size_t>(8, static_cast<size_t>(static_cast<float>(most) * share)); };
    switch (style) {
    case VisualizerStyle::Bubbles: {
        constexpr int groups = 16;
        for (int g = 0; g < groups; ++g) {
            const float v = GroupLevel(a, g, groups);
            for (int n = Due(scene.emit[g], v > 0.08f ? 0.4f + 7.0f * v * v : 0.0f, dt); n > 0 && list.size() < cap(kMaxBubbles); --n)
                list.push_back({.x = (g + scene.Uniform(0.1f, 0.9f)) / groups, .y = -0.02f,
                                .vy = 0.10f + 0.22f * v + scene.Uniform(0.0f, 0.05f),
                                .size = 0.012f + 0.035f * v * scene.Uniform(0.6f, 1.0f), .phase = scene.Uniform(0.0f, 2 * kPi),
                                .limit = scene.Uniform(0.82f, 1.0f), .tone = (g + 0.5f) / groups});
        }
        for (auto& p : list) {
            p.age += dt;
            if (p.kind) continue;
            p.vy += 0.05f * dt;
            p.y += p.vy * dt;
            if (p.y >= p.limit) {
                p.kind = 1;
                p.age = 0.0f;
                p.life = 0.3f;
            }
        }
        std::erase_if(list, [](const Particle& p) { return p.kind && p.age >= p.life; });
        break;
    }
    case VisualizerStyle::Lightning: {
        scene.slowBass += (a.bass - scene.slowBass) * std::min(1.0f, 1.5f * dt);
        scene.cooldown = std::max(0.0f, scene.cooldown - dt);
        scene.flash = std::max(0.0f, scene.flash - dt);
        scene.quiet += dt;
        const bool hit = a.bass > 0.2f && a.bass > scene.slowBass * 1.3f + 0.03f;
        const bool restless = scene.quiet > 1.4f && a.energy > 0.22f; // music without clear bass hits
        if ((hit || restless) && scene.cooldown <= 0.0f && scene.bolts.size() < kMaxBolts) {
            Strike(scene, hit ? std::min(1.0f, 0.55f + a.bass) : 0.6f);
            scene.cooldown = 0.14f;
            scene.quiet = 0.0f;
            scene.flash = kFlashLife;
        }
        for (auto& bolt : scene.bolts) bolt.age += dt;
        std::erase_if(scene.bolts, [](const Bolt& bolt) { return bolt.age >= kBoltLife; });
        float treble = 0.0f;
        for (int b = 44; b < kBands; ++b) treble += a.level[b];
        treble /= kBands - 44;
        for (int n = Due(scene.emit[0], 45.0f * treble * treble, dt); n > 0 && list.size() < cap(kMaxSparks); --n) {
            const float angle = scene.Uniform(0.0f, 2 * kPi), speed = scene.Uniform(0.15f, 0.5f);
            list.push_back({.x = scene.Uniform(0.05f, 0.95f), .y = scene.Uniform(0.35f, 0.95f), .vx = std::cos(angle) * speed,
                            .vy = std::sin(angle) * speed, .size = scene.Uniform(0.6f, 1.4f), .life = scene.Uniform(0.2f, 0.45f),
                            .tone = scene.Uniform(0.0f, 1.0f)});
        }
        for (auto& p : list) {
            p.age += dt;
            p.vy -= 0.6f * dt;
            p.x += p.vx * dt;
            p.y += p.vy * dt;
        }
        std::erase_if(list, [](const Particle& p) { return p.age >= p.life; });
        break;
    }
    case VisualizerStyle::Notes: {
        constexpr int groups = 8;
        for (int g = 0; g < groups; ++g) {
            const float v = GroupLevel(a, g, groups);
            for (int n = Due(scene.emit[g], v > 0.12f ? 0.25f + 2.6f * v * v : 0.0f, dt); n > 0 && list.size() < cap(kMaxNotes); --n) {
                const int glyph = scene.Uniform(0.0f, 1.0f) < 0.05f ? 4 : std::min(3, static_cast<int>(scene.Uniform(0.0f, 4.0f)));
                list.push_back({.x = (g + scene.Uniform(0.15f, 0.85f)) / groups, .y = -0.06f, .vx = scene.Uniform(-0.02f, 0.02f),
                                .vy = 0.08f + 0.14f * v, .size = 0.05f + 0.07f * v, .life = scene.Uniform(4.5f, 7.0f),
                                .angle = scene.Uniform(-20.0f, 20.0f), .spin = scene.Uniform(-35.0f, 35.0f),
                                .phase = scene.Uniform(0.0f, 2 * kPi), .tone = (g + 0.5f) / groups, .glyph = glyph});
            }
        }
        for (auto& p : list) {
            p.age += dt;
            p.x += (p.vx + 0.025f * std::sin(p.age * 1.3f + p.phase)) * dt;
            p.y += p.vy * dt;
            p.angle += p.spin * dt;
        }
        std::erase_if(list, [](const Particle& p) { return p.age >= p.life || p.y > 1.2f; });
        break;
    }
    case VisualizerStyle::Fountains: { // jet height follows the level (launch speed sqrt(2 g h)); a falling drop splashes
        for (int j = 0; j < kJets; ++j) {
            const float v = GroupLevel(a, j, kJets);
            const float lift = std::sqrt(2 * kGravity * (0.08f + 0.85f * v));
            for (int n = Due(scene.emit[j], v > 0.06f ? 45.0f : 0.0f, dt); n > 0 && list.size() < cap(kMaxDrops); --n)
                list.push_back({.x = (j + 0.5f) / kJets, .y = 0.0f,
                                .vx = scene.Uniform(-0.035f, 0.035f) * (0.5f + v) + 0.04f * std::sin(scene.clock * 0.9f + j * 0.6f),
                                .vy = lift * scene.Uniform(0.92f, 1.0f), .size = scene.Uniform(0.8f, 1.2f), .life = 10.0f,
                                .tone = (j + 0.5f) / kJets});
        }
        auto& splashes = scene.spare;
        splashes.clear();
        for (auto& p : list) {
            p.age += dt;
            p.vy -= kGravity * dt;
            p.x += p.vx * dt;
            p.y += p.vy * dt;
            if (!p.kind && p.y < 0.0f && p.vy < 0.0f) {
                p.age = p.life;
                for (int k = 0; k < 2 && list.size() + splashes.size() < cap(kMaxDrops); ++k)
                    splashes.push_back({.x = p.x, .y = 0.0f, .vx = scene.Uniform(-0.12f, 0.12f), .vy = scene.Uniform(0.15f, 0.45f),
                                        .size = 0.6f, .life = 0.35f, .tone = p.tone, .kind = 1});
            }
        }
        std::erase_if(list, [](const Particle& p) { return p.age >= p.life || (p.kind && p.y < -0.02f); });
        list.insert(list.end(), splashes.begin(), splashes.end());
        break;
    }
    case VisualizerStyle::Starfield: { // x: distance from the center (1 = a corner), y: where the streak starts, angle: heading
        scene.slowBass += (a.bass - scene.slowBass) * std::min(1.0f, 4.0f * dt);
        const float rush = 0.35f + 2.2f * scene.slowBass + 0.8f * a.energy;
        if (scene.emit[1] == 0.0f) { // the sky starts already populated
            scene.emit[1] = 1.0f;
            for (int n = 0; n < 220 && list.size() < cap(kMaxStars); ++n)
                list.push_back({.x = scene.Uniform(0.02f, 1.1f), .vx = scene.Uniform(0.7f, 1.3f), .size = scene.Uniform(0.6f, 1.4f),
                                .angle = scene.Uniform(0.0f, 2 * kPi), .tone = scene.Uniform(0.0f, 1.0f)});
        }
        for (int n = Due(scene.emit[0], 70.0f + 150.0f * a.energy, dt); n > 0 && list.size() < cap(kMaxStars); --n)
            list.push_back({.x = scene.Uniform(0.02f, 0.12f), .vx = scene.Uniform(0.7f, 1.3f), .size = scene.Uniform(0.6f, 1.4f),
                            .angle = scene.Uniform(0.0f, 2 * kPi), .tone = scene.Uniform(0.0f, 1.0f)});
        for (auto& p : list) {
            const float travel = p.vx * (0.08f + p.x) * rush; // perspective: the farther, the faster
            p.y = std::max(0.0f, p.x - 0.05f * travel);
            p.x += travel * dt;
        }
        std::erase_if(list, [](const Particle& p) { return p.x > 1.15f; });
        break;
    }
    case VisualizerStyle::Fireworks: { // kind 1: rocket climbing to its apex, 0: spark (velocities in units/s), 2: flash of a burst
        scene.slowBass += (a.bass - scene.slowBass) * std::min(1.0f, 1.5f * dt);
        scene.cooldown = std::max(0.0f, scene.cooldown - dt);
        scene.quiet += dt;
        const bool hit = a.bass > 0.2f && a.bass > scene.slowBass * 1.3f + 0.03f;
        const bool restless = scene.quiet > 1.6f && a.energy > 0.2f; // music without clear bass hits
        if ((hit || restless) && scene.cooldown <= 0.0f && list.size() < cap(kMaxFireworks)) {
            const float apex = scene.Uniform(0.5f, 0.88f), flight = scene.Uniform(0.6f, 0.85f);
            list.push_back({.x = scene.Uniform(0.12f, 0.88f), .vx = scene.Uniform(-0.05f, 0.05f), .size = hit ? 1.0f : 0.6f,
                            .life = flight, .limit = 2.0f * apex / flight, .tone = scene.Uniform(0.0f, 1.0f), .kind = 1});
            scene.cooldown = 0.18f;
            scene.quiet = 0.0f;
        }
        auto& bursts = scene.spare;
        bursts.clear();
        for (auto& p : list) {
            p.age += dt;
            if (p.kind == 2) continue;
            if (p.kind == 1) { // launch speed `limit` falls to zero at the apex
                p.vy = p.limit * std::max(0.0f, 1.0f - p.age / p.life);
                p.x += p.vx * dt;
                p.y += p.vy * dt;
                if (p.age < p.life) continue;
                const int count = static_cast<int>(22.0f + 34.0f * std::min(1.0f, p.size * (0.4f + a.energy)));
                const bool ring = scene.Uniform(0.0f, 1.0f) < 0.35f;
                const float reach = scene.Uniform(0.28f, 0.5f);
                for (int k = 0; k < count && list.size() + bursts.size() < cap(kMaxFireworks); ++k) {
                    const float angle = ring ? 2 * kPi * k / count : scene.Uniform(0.0f, 2 * kPi);
                    const float speed = ring ? reach : reach * std::sqrt(scene.Uniform(0.05f, 1.0f));
                    bursts.push_back({.x = p.x, .y = p.y, .vx = std::cos(angle) * speed, .vy = std::sin(angle) * speed,
                                      .size = scene.Uniform(0.7f, 1.2f), .life = scene.Uniform(0.9f, 1.5f),
                                      .tone = std::clamp(p.tone + scene.Uniform(-0.1f, 0.1f), 0.0f, 1.0f)});
                }
                bursts.push_back({.x = p.x, .y = p.y, .size = p.size, .life = 0.28f, .tone = p.tone, .kind = 2});
                continue;
            }
            p.vx -= p.vx * kSparkDrag * dt;
            p.vy += (-kSparkGravity - kSparkDrag * p.vy) * dt;
            p.dx += p.vx * dt;
            p.dy += p.vy * dt;
        }
        std::erase_if(list, [](const Particle& p) { return p.age >= p.life; });
        list.insert(list.end(), bursts.begin(), bursts.end());
        break;
    }
    default:
        break;
    }
}

struct Surface {
    ComPtr<ID2D1HwndRenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> solid;
    ComPtr<ID2D1LinearGradientBrush> backdrop, ramp;
    std::array<ComPtr<ID2D1RadialGradientBrush>, 3> lights;
    int painted = -1; // style, color version and rotation step the gradient brushes were built for
    unsigned version = 0;
    int step = -1;
    bool software = false; // created with the CPU rasterizer
    void Reset() { *this = Surface{}; }
};

struct View {
    HWND hwnd = nullptr;
    bool full = false;
    bool panel = false;
    bool active = false;
    bool floating = false;
    bool stand = false; // panel standing in for a video picture: shows `caption`, no demo or waiting hints
    bool lyricsPreview = false; // panel of the Karaoke page: sample lines when there are no lyrics to follow
    HWND notify = nullptr; // floating view: notified (WM_APP_REFRESH) on open and close
    std::wstring caption;
    ULONGLONG opened = 0;
    int failures = 0; // consecutive frames whose present failed
    ULONGLONG retryAt = 0;
    Surface surface;
};

struct Glyph {
    ComPtr<ID2D1PathGeometry> path;
    D2D1_POINT_2F center{};
};

struct VisualizerState {
    View preview{.full = false}, full{.full = true}, floating{.floating = true};
    FullScreenCursor cursor;
    std::vector<View*> panelViews;
    Loopback capture;
    Analyzer analyzer;
    BandMeter bands;
    Samples samples{};
    Scene scene;
    bool live = false;
    bool demo = false;
    bool idleOnly = false; // the demo only feeds panels standing in for a picture: it runs at a low level
    std::chrono::steady_clock::time_point last{}, epoch = std::chrono::steady_clock::now();
    FrameGovernor governor;
    VisualDetail detail = VisualDetailOf(0);
    double spentMs = 0.0; // UI-thread cost of the frames drawn since the previous tick
    unsigned rendered = 0;
    unsigned long long ticks = 0, frames = 0;
    HWND clock = nullptr;
    UINT clockMs = 0;
    ComPtr<ID2D1Factory> d2d;
    bool software = false; // the adapter never presented a frame: every surface rasterizes on the CPU
    bool presented = false; // a hardware surface presented at least once
    ComPtr<ID2D1StrokeStyle> round, dots;
    ComPtr<IDWriteFactory> write;
    ComPtr<IDWriteTextFormat> caption, title, notes;
    ComPtr<IDWriteInlineObject> ellipsis;
    std::array<Glyph, 5> glyphs;
    bool glyphsBuilt = false;
    std::optional<VisualizerStyle> style;
    std::optional<VisualizerPlacement> placement;
    std::array<std::optional<VisualizerPalette>, kStyleCount> palettes;
    unsigned paletteVersion = 1;
    int meters = 0;
    int panels = 0;
};

VisualizerState& State() {
    static VisualizerState state;
    return state;
}

void Redraw() {
    auto& s = State();
    for (View* view : {&s.preview, &s.full, &s.floating}) if (view->hwnd) InvalidateRect(view->hwnd, nullptr, FALSE);
}

bool EnsureFactories() {
    auto& s = State();
    if (!s.d2d && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, s.d2d.GetAddressOf()))) return false;
    for (const auto dash : {D2D1_DASH_STYLE_SOLID, D2D1_DASH_STYLE_DOT}) {
        auto& stroke = dash == D2D1_DASH_STYLE_DOT ? s.dots : s.round;
        const auto properties = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                            D2D1_LINE_JOIN_ROUND, 10.0f, dash);
        if (!stroke && FAILED(s.d2d->CreateStrokeStyle(properties, nullptr, 0, &stroke))) return false;
    }
    if (!s.write) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(s.write.GetAddressOf())))) return false;
        const auto format = [&](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight, ComPtr<IDWriteTextFormat>& out) {
            if (FAILED(s.write->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                                 DWRITE_FONT_STRETCH_NORMAL, size, UiLocaleName().c_str(), &out))) return false;
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            return true;
        };
        if (!format(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, s.caption) ||
            !format(L"Segoe UI Variable Text", 22.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, s.title)) {
            lyricspaint::Release();
            s.write.Reset();
            return false;
        }
        if (SUCCEEDED(s.write->CreateEllipsisTrimmingSign(s.caption.Get(), &s.ellipsis))) {
            const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            s.caption->SetTrimming(&trimming, s.ellipsis.Get());
        }
        if (format(L"Segoe UI Symbol", 48.0f, DWRITE_FONT_WEIGHT_NORMAL, s.notes)) {
            s.notes->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            s.notes->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    return true;
}

// Outlines of the note glyphs: filling a cached geometry costs far less than laying out and rasterizing text for every
// note of every frame, and it scales and rotates without resampling. A glyph the font lacks keeps a null path (text fallback).
void EnsureGlyphs() {
    auto& s = State();
    if (s.glyphsBuilt) return;
    s.glyphsBuilt = true;
    ComPtr<IDWriteFontCollection> fonts;
    ComPtr<IDWriteFontFamily> family;
    ComPtr<IDWriteFont> font;
    ComPtr<IDWriteFontFace> face;
    UINT32 index = 0;
    BOOL exists = FALSE;
    if (!s.write || FAILED(s.write->GetSystemFontCollection(&fonts, FALSE)) || FAILED(fonts->FindFamilyName(L"Segoe UI Symbol", &index, &exists)) ||
        !exists || FAILED(fonts->GetFontFamily(index, &family)) ||
        FAILED(family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font)) ||
        FAILED(font->CreateFontFace(&face))) return;
    static constexpr UINT32 codes[] = {0x266A, 0x266B, 0x2669, 0x266C, 0x1D11E};
    for (size_t i = 0; i < s.glyphs.size(); ++i) {
        UINT16 glyph = 0;
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(face->GetGlyphIndices(&codes[i], 1, &glyph)) || !glyph || FAILED(s.d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) continue;
        D2D1_RECT_F box{};
        sink->SetFillMode(D2D1_FILL_MODE_WINDING);
        if (SUCCEEDED(face->GetGlyphRunOutline(48.0f, &glyph, nullptr, nullptr, 1, FALSE, FALSE, sink.Get())) && SUCCEEDED(sink->Close()) &&
            SUCCEEDED(path->GetBounds(nullptr, &box)) && box.right > box.left)
            s.glyphs[i] = {path, {(box.left + box.right) / 2, (box.top + box.bottom) / 2}};
    }
}

bool EnsureSurface(View& view) {
    Surface& surface = view.surface;
    if (surface.target) return true;
    if (!EnsureFactories()) return false;
    RECT client{};
    GetClientRect(view.hwnd, &client);
    // 96 DPI: one Direct2D unit is one pixel; the renderer scales sizes itself.
    const bool software = State().software;
    const auto properties = D2D1::RenderTargetProperties(software ? D2D1_RENDER_TARGET_TYPE_SOFTWARE : D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                         D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    const auto hwnd = D2D1::HwndRenderTargetProperties(view.hwnd, D2D1::SizeU(client.right, client.bottom), D2D1_PRESENT_OPTIONS_IMMEDIATELY);
    if (FAILED(State().d2d->CreateHwndRenderTarget(properties, hwnd, surface.target.GetAddressOf())) ||
        FAILED(surface.target->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1), &surface.solid))) {
        surface.Reset();
        return false;
    }
    surface.software = software;
    return true;
}

bool PaintBrushes(Surface& surface, VisualizerStyle style, const Colors& colors, unsigned version, int step) {
    if (surface.backdrop && surface.painted == static_cast<int>(style) && surface.version == version && surface.step == step) return true;
    auto* t = surface.target.Get();
    const auto linear = [t](const D2D1_GRADIENT_STOP* stops, UINT32 count, ComPtr<ID2D1LinearGradientBrush>& brush) {
        brush.Reset();
        ComPtr<ID2D1GradientStopCollection> collection;
        return SUCCEEDED(t->CreateGradientStopCollection(stops, count, &collection)) &&
               SUCCEEDED(t->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, 0}, {0, 1}), collection.Get(), &brush));
    };
    const D2D1_COLOR_F& back = colors.background;
    const auto dim = [&back](float f) { return D2D1::ColorF(back.r * f, back.g * f, back.b * f); };
    const D2D1_GRADIENT_STOP backdrop[] = {{0.0f, dim(1.0f)}, {0.55f, dim(0.5f)}, {1.0f, dim(0.15f)}};
    std::array<D2D1_GRADIENT_STOP, 9> ramp{};
    for (size_t i = 0; i < ramp.size(); ++i) {
        const float p = static_cast<float>(i) / (ramp.size() - 1);
        ramp[i] = {p, colors.at(p)};
    }
    bool ok = linear(backdrop, 3, surface.backdrop) && linear(ramp.data(), static_cast<UINT32>(ramp.size()), surface.ramp);
    const D2D1_COLOR_F spots[] = {colors.at(0.0f), colors.at(1.0f), colors.at(0.5f)};
    for (size_t i = 0; ok && i < surface.lights.size(); ++i) {
        const D2D1_GRADIENT_STOP stops[] = {{0.0f, spots[i]}, {1.0f, D2D1::ColorF(spots[i].r, spots[i].g, spots[i].b, 0.0f)}};
        ComPtr<ID2D1GradientStopCollection> collection;
        surface.lights[i].Reset();
        ok = SUCCEEDED(t->CreateGradientStopCollection(stops, 2, &collection)) &&
             SUCCEEDED(t->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({0, 0}, {0, 0}, 1, 1), collection.Get(),
                                                    &surface.lights[i]));
    }
    if (!ok) {
        surface.backdrop.Reset();
        return false;
    }
    surface.painted = static_cast<int>(style);
    surface.version = version;
    surface.step = step;
    return true;
}

// 124 BPM loop (A minor, F, C, G): kick, bass, pad, arpeggio and hi-hat, so every style has something to show
// in the studio preview when nothing plays. `now` is in seconds since the start.
void Demo(Samples& out, double now) {
    constexpr double kRate = 48000.0, kBeat = 60.0 / 124.0, kTau = 6.283185307179586;
    constexpr double roots[4] = {110.0, 87.307, 130.813, 97.999};
    constexpr double chords[4][3] = {{1.0, 1.1892, 1.4983}, {1.0, 1.2599, 1.4983}, {1.0, 1.2599, 1.4983}, {1.0, 1.2599, 1.4983}};
    for (size_t i = 0; i < out.size(); ++i) {
        const double t = now - static_cast<double>(out.size() - 1 - i) / kRate;
        if (t < 0) { out[i] = 0.0f; continue; }
        const double beats = t / kBeat;
        const int bar = static_cast<int>(beats / 4) % 4;
        const double inBeat = (beats - std::floor(beats)) * kBeat;
        const double inEighth = std::fmod(beats * 2, 1.0) * kBeat / 2;
        const double inSixteenth = std::fmod(beats * 4, 1.0) * kBeat / 4;
        const double root = roots[bar];
        double v = 0.55 * std::exp(-inBeat * 9.0) * std::sin(kTau * (50.0 * inBeat + 12.0 * (1.0 - std::exp(-inBeat * 30.0))));
        v += 0.16 * std::exp(-inEighth * 6.0) * std::sin(kTau * root * t);
        for (const double ratio : chords[bar]) v += 0.045 * (0.7 + 0.3 * std::sin(kTau * 0.5 * t)) * std::sin(kTau * root * 4 * ratio * t);
        const double arp = root * 8 * chords[bar][static_cast<int>(beats * 4) % 3];
        v += 0.07 * std::exp(-inSixteenth * 14.0) * std::sin(kTau * arp * t);
        if (std::fmod(beats, 1.0) >= 0.5) { // off-beat hi-hat: deterministic white noise
            uint32_t n = static_cast<uint32_t>(t * kRate) * 2654435761u;
            n ^= n >> 15;
            n *= 2246822519u;
            v += 0.09 * std::exp(-inEighth * 55.0) * ((n >> 8) / 8388608.0 - 1.0);
        }
        out[i] = static_cast<float>(std::clamp(v, -1.0, 1.0));
    }
}

void Advance() {
    auto& s = State();
    const auto now = std::chrono::steady_clock::now();
    if (s.last.time_since_epoch().count() && now - s.last < std::chrono::milliseconds(8)) return;
    const float dt = s.last.time_since_epoch().count() ? std::min(0.1f, std::chrono::duration<float>(now - s.last).count()) : 0.016f;
    s.last = now;
    DWORD rate = 48000;
    s.live = s.capture.Snapshot(s.samples, rate);
    s.demo = !s.live && s.panels > 0 && !s.full.hwnd && !s.preview.hwnd && !s.floating.hwnd;
    if (s.demo) {
        rate = 48000;
        Demo(s.samples, std::chrono::duration<double>(now - s.epoch).count());
        s.idleOnly = std::none_of(s.panelViews.begin(), s.panelViews.end(), [](const View* v) { return v->active && !v->stand; });
        if (s.idleOnly) for (float& v : s.samples) v *= kIdleGain;
    } else if (!s.live) s.samples.fill(0.0f);
    s.analyzer.Update(s.samples, rate, dt);
    Simulate(s.scene, s.analyzer, CurrentVisualizerStyle(), dt, s.detail.count);
}

void Label(ID2D1RenderTarget* t, IDWriteTextFormat* format, ID2D1SolidColorBrush* brush, const std::wstring& text,
              const D2D1_RECT_F& box, float scale, D2D1_COLOR_F color, DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
    format->SetTextAlignment(align);
    brush->SetColor(color);
    t->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale));
    t->DrawText(text.c_str(), static_cast<UINT32>(text.size()), format,
                D2D1::RectF(box.left / scale, box.top / scale, box.right / scale, box.bottom / scale), brush,
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
    t->SetTransform(D2D1::Matrix3x2F::Identity());
}

// Side the bars grow toward from their base: up (dir = -1) or down (+1).
struct Side { float base, dir, extent; };

int SidesOf(VisualizerPlacement where, float top, float bottom, Side (&sides)[2]) {
    const float mid = (top + bottom) / 2;
    switch (where) {
    case VisualizerPlacement::Top: sides[0] = {top, 1.0f, bottom - top}; return 1;
    case VisualizerPlacement::Center: sides[0] = {mid, -1.0f, mid - top}; sides[1] = {mid, 1.0f, bottom - mid}; return 2;
    default: sides[0] = {bottom, -1.0f, bottom - top}; return 1;
    }
}

D2D1_RECT_F Span(float x0, float x1, float base, float dir, float length) {
    return dir < 0 ? D2D1::RectF(x0, base - length, x1, base) : D2D1::RectF(x0, base, x1, base + length);
}

struct Stage {
    float left, top, right, bottom, scale;
    float width() const { return right - left; }
    float height() const { return bottom - top; }
    float unit() const { return std::min(width(), height()); }
    D2D1_POINT_2F at(float x, float y) const { return {left + x * width(), bottom - y * height()}; }
};

ComPtr<ID2D1PathGeometry> Polyline(const std::vector<D2D1_POINT_2F>& points, const Stage& stage) {
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (points.size() < 2 || FAILED(State().d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return nullptr;
    sink->BeginFigure(stage.at(points[0].x, points[0].y), D2D1_FIGURE_BEGIN_HOLLOW);
    for (size_t i = 1; i < points.size(); ++i) sink->AddLine(stage.at(points[i].x, points[i].y));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    return SUCCEEDED(sink->Close()) ? path : nullptr;
}

// Smooth curve (Catmull-Rom converted to Bezier) through `count` levels 0..1 spread from left to right. It grows from
// the base up (Bottom), down (Top) or both ways (Center, extent = half height); closed fills the shape, else an open stroke.
ComPtr<ID2D1PathGeometry> SpectrumPath(const float* values, int count, float left, float right, float base, float extent,
                                       VisualizerPlacement where, bool closed) {
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (count < 2 || FAILED(State().d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return nullptr;
    const auto point = [&](int i, float dir) {
        i = std::clamp(i, 0, count - 1);
        return D2D1::Point2F(left + (right - left) * i / (count - 1), base + dir * std::clamp(values[i], 0.0f, 1.0f) * extent);
    };
    const auto trace = [&](float dir, int from, int step) {
        const float lo = std::min(base, base + dir * extent), hi = std::max(base, base + dir * extent);
        for (int i = from; i + step >= 0 && i + step < count; i += step) {
            const auto p0 = point(i - step, dir), p1 = point(i, dir), p2 = point(i + step, dir), p3 = point(i + 2 * step, dir);
            sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(p1.x + (p2.x - p0.x) / 6, std::clamp(p1.y + (p2.y - p0.y) / 6, lo, hi)),
                                                D2D1::Point2F(p2.x - (p3.x - p1.x) / 6, std::clamp(p2.y - (p3.y - p1.y) / 6, lo, hi)), p2));
        }
    };
    const auto begin = closed ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW;
    const auto end = closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN;
    if (where == VisualizerPlacement::Center) {
        sink->BeginFigure(point(0, -1), begin);
        trace(-1, 0, 1);
        if (closed) {
            sink->AddLine(point(count - 1, 1));
        } else {
            sink->EndFigure(end);
            sink->BeginFigure(point(count - 1, 1), begin);
        }
        trace(1, count - 1, -1);
        sink->EndFigure(end);
    } else {
        const float dir = where == VisualizerPlacement::Top ? 1.0f : -1.0f;
        if (closed) {
            sink->BeginFigure({left, base}, begin);
            sink->AddLine(point(0, dir));
        } else {
            sink->BeginFigure(point(0, dir), begin);
        }
        trace(dir, 0, 1);
        if (closed) sink->AddLine({right, base});
        sink->EndFigure(end);
    }
    return SUCCEEDED(sink->Close()) ? path : nullptr;
}

void DrawEqLine(Surface& surface, const Analyzer& a, const Colors& colors, float left, float right, const Side& side,
                float extent, VisualizerPlacement where, float scale, float strength) {
    auto& s = State();
    auto* t = surface.target.Get();
    auto* gradient = surface.ramp.Get();
    auto* solid = surface.solid.Get();
    gradient->SetStartPoint({left, 0});
    gradient->SetEndPoint({right, 0});
    if (const auto area = SpectrumPath(a.level.data(), kBands, left, right, side.base, extent, where, true)) {
        gradient->SetOpacity(0.24f * strength);
        t->FillGeometry(area.Get(), gradient);
    }
    solid->SetColor(colors.highlight(0.22f * strength));
    t->DrawLine({left, side.base}, {right, side.base}, solid, std::max(1.0f, scale));
    if (const auto line = SpectrumPath(a.level.data(), kBands, left, right, side.base, extent, where, false)) {
        if (s.detail.glow) {
            gradient->SetOpacity(0.2f * strength);
            t->DrawGeometry(line.Get(), gradient, 9.0f * scale, s.round.Get());
        }
        gradient->SetOpacity(strength);
        t->DrawGeometry(line.Get(), gradient, 2.5f * scale, s.round.Get());
    }
    if (const auto crest = s.detail.glow ? SpectrumPath(a.peak.data(), kBands, left, right, side.base, extent, where, false) : nullptr) {
        solid->SetColor(colors.highlight(0.6f * strength));
        t->DrawGeometry(crest.Get(), solid, 1.6f * scale, s.dots.Get());
    }
    gradient->SetOpacity(1.0f);
}

void DrawBubbles(Surface& surface, const Scene& scene, const Analyzer& a, const Colors& colors, const Stage& stage) {
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const float pitch = stage.width() / kBands;
    for (int i = 0; i < kBands; ++i) {
        solid->SetColor(colors.at(i / (kBands - 1.0f), 0.18f));
        const float x = stage.left + i * pitch;
        t->FillRectangle(D2D1::RectF(x, stage.bottom - a.level[i] * stage.height() * 0.12f, x + pitch * 0.8f, stage.bottom), solid);
    }
    const float line = std::max(1.0f, 1.3f * stage.scale);
    for (const auto& p : scene.particles) {
        const D2D1_POINT_2F c = stage.at(p.x + 0.012f * std::sin(p.age * 3.0f + p.phase), p.y);
        const float radius = std::max(1.5f * stage.scale, p.size * stage.unit());
        const D2D1_COLOR_F color = colors.at(p.tone);
        if (p.kind) {
            const float f = std::clamp(p.age / p.life, 0.0f, 1.0f), grown = radius * (1.0f + 0.9f * f);
            solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.8f * (1.0f - f)));
            t->DrawEllipse(D2D1::Ellipse(c, grown, grown), solid, line);
            continue;
        }
        solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.16f));
        t->FillEllipse(D2D1::Ellipse(c, radius, radius), solid);
        solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.85f));
        t->DrawEllipse(D2D1::Ellipse(c, radius, radius), solid, line);
        solid->SetColor(colors.highlight(0.75f));
        t->FillEllipse(D2D1::Ellipse({c.x - radius * 0.38f, c.y - radius * 0.38f}, radius * 0.24f, radius * 0.17f), solid);
    }
}

void DrawLaser(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    constexpr int sources = 3, beams = 8, total = sources * beams;
    constexpr float origins[sources] = {0.18f, 0.5f, 0.82f};
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const bool halo = State().detail.glow;
    const float reach = std::hypot(stage.width(), stage.height()) * 1.1f;
    for (int k = 0; k < sources; ++k) {
        const D2D1_POINT_2F o = stage.at(origins[k], 0.0f);
        const float sweep = 0.38f * std::sin(time * (0.55f + 0.17f * k) + 2.1f * k);
        for (int b = 0; b < beams; ++b) {
            const int index = k * beams + b;
            float v = 0.0f;
            for (int band = index * kBands / total; band < (index + 1) * kBands / total; ++band) v = std::max(v, a.level[band]);
            if (v < 0.06f) continue;
            const float angle = -kPi / 2 + (2.0f * b / (beams - 1) - 1.0f) * 0.7f + sweep;
            const float length = reach * (0.35f + 0.65f * v);
            const D2D1_POINT_2F end{o.x + std::cos(angle) * length, o.y + std::sin(angle) * length};
            const D2D1_COLOR_F color = colors.at(index / (total - 1.0f));
            // Flat caps: antialiased round caps on strokes this long cost tens of milliseconds a frame; the source glow hides the start.
            if (halo) {
                solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.04f + 0.12f * v));
                t->DrawLine(o, end, solid, (5.0f + 12.0f * v) * stage.scale);
            }
            solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.5f + 0.5f * v));
            t->DrawLine(o, end, solid, (1.4f + 1.6f * v) * stage.scale);
            solid->SetColor(colors.highlight(0.8f * v));
            t->DrawLine(o, end, solid, 0.7f * stage.scale);
        }
        const float glow = (6.0f + 12.0f * a.bass) * stage.scale;
        solid->SetColor(colors.at(k / (sources - 1.0f), 0.25f + 0.5f * a.bass));
        t->FillEllipse(D2D1::Ellipse(o, glow, glow), solid);
        solid->SetColor(colors.highlight(0.9f));
        t->FillEllipse(D2D1::Ellipse(o, 2.5f * stage.scale, 2.5f * stage.scale), solid);
    }
}

void DrawLightning(Surface& surface, const Scene& scene, const Analyzer& a, const Colors& colors, const Stage& stage) {
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    auto* round = State().round.Get();
    if (scene.flash > 0.0f) {
        const D2D1_COLOR_F sky = colors.at(0.5f);
        const D2D1_SIZE_F size = t->GetSize();
        solid->SetColor(D2D1::ColorF(sky.r, sky.g, sky.b, 0.28f * scene.flash / kFlashLife));
        t->FillRectangle(D2D1::RectF(0, 0, size.width, size.height), solid);
    }
    const bool halo = State().detail.glow;
    struct Pass { float width, tone, alpha; bool core; };
    constexpr Pass passes[] = {{16.0f, 0.15f, 0.16f, false}, {6.0f, 0.6f, 0.45f, false}, {2.0f, 0.0f, 1.0f, true}};
    for (const auto& bolt : scene.bolts) {
        const float f = bolt.age / kBoltLife;
        const float flicker = 0.75f + 0.25f * std::sin(bolt.age * 95.0f);
        const float alpha = bolt.strength * (1.0f - f) * (1.0f - f) * flicker;
        for (size_t k = 0; k < bolt.strokes.size(); ++k) {
            const auto path = Polyline(bolt.strokes[k], stage);
            if (!path) continue;
            const float thin = k ? 0.55f : 1.0f;
            for (const auto& pass : passes) {
                if (!halo && pass.width > 10.0f) continue;
                solid->SetColor(pass.core ? colors.highlight(alpha) : colors.at(pass.tone, pass.alpha * alpha));
                t->DrawGeometry(path.Get(), solid, std::max(1.0f, pass.width * thin * stage.scale), round);
            }
        }
    }
    for (const auto& p : scene.particles) {
        const float radius = std::max(stage.scale, p.size * stage.unit() * 0.004f);
        solid->SetColor(colors.at(p.tone, 1.0f - p.age / p.life));
        t->FillEllipse(D2D1::Ellipse(stage.at(p.x, p.y), radius, radius), solid);
    }
    const Side ground{stage.bottom, -1.0f, stage.height()};
    DrawEqLine(surface, a, colors, stage.left, stage.right, ground, stage.height() * 0.22f, VisualizerPlacement::Bottom,
               stage.scale, 0.45f);
}

void DrawNotes(Surface& surface, const Scene& scene, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    auto& s = State();
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    constexpr int points = 48;
    const float spacing = 0.05f, swell = 0.02f + 0.05f * a.energy;
    solid->SetColor(colors.highlight(0.2f));
    for (int line = 0; line < 5; ++line) {
        std::vector<D2D1_POINT_2F> staff(points);
        for (int i = 0; i < points; ++i) {
            const float x = static_cast<float>(i) / (points - 1);
            staff[i] = {x, 0.45f + (line - 2) * spacing + swell * std::sin(x * 2 * kPi * 1.5f + time * 0.8f + line * 0.15f)};
        }
        if (const auto path = Polyline(staff, stage)) t->DrawGeometry(path.Get(), solid, std::max(1.0f, stage.scale), s.round.Get());
    }
    if (!s.notes) return;
    EnsureGlyphs();
    static constexpr const wchar_t* glyphs[] = {L"\u266A", L"\u266B", L"\u2669", L"\u266C", L"\U0001D11E"};
    const D2D1_RECT_F box = D2D1::RectF(-48.0f, -48.0f, 48.0f, 48.0f);
    for (const auto& p : scene.particles) {
        const float fade = std::clamp(std::min({p.age / 0.4f, (p.life - p.age) / 0.8f, (1.2f - p.y) / 0.25f}), 0.0f, 1.0f);
        if (fade <= 0.0f) continue;
        const int index = std::clamp(p.glyph, 0, 4);
        const std::wstring_view glyph = glyphs[index];
        const Glyph& outline = s.glyphs[index];
        const D2D1_POINT_2F c = stage.at(p.x, p.y);
        const float size = p.size * stage.height() / 48.0f;
        const D2D1_COLOR_F color = colors.at(p.tone);
        for (const float halo : {1.18f, 1.0f}) {
            if (halo > 1.0f && !s.detail.glow) continue;
            solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, (halo > 1.0f ? 0.25f : 1.0f) * fade));
            const auto turn = D2D1::Matrix3x2F::Scale(size * halo, size * halo) * D2D1::Matrix3x2F::Rotation(p.angle) *
                              D2D1::Matrix3x2F::Translation(c.x, c.y);
            if (outline.path) {
                t->SetTransform(D2D1::Matrix3x2F::Translation(-outline.center.x, -outline.center.y) * turn);
                t->FillGeometry(outline.path.Get(), solid);
            } else {
                t->SetTransform(turn);
                t->DrawText(glyph.data(), static_cast<UINT32>(glyph.size()), s.notes.Get(), box, solid);
            }
        }
    }
    t->SetTransform(D2D1::Matrix3x2F::Identity());
}

void DrawFountains(Surface& surface, const Scene& scene, const Analyzer& a, const Colors& colors, const Stage& stage) {
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    auto* ramp = surface.ramp.Get();
    ramp->SetStartPoint({stage.left, 0});
    ramp->SetEndPoint({stage.right, 0});
    ramp->SetOpacity(0.35f);
    const float basin = stage.height() * (0.04f + 0.02f * a.bass);
    t->FillRectangle(D2D1::RectF(stage.left, stage.bottom - basin, stage.right, stage.bottom + 2 * stage.scale), ramp);
    ramp->SetOpacity(1.0f);
    solid->SetColor(colors.highlight(0.35f));
    t->DrawLine({stage.left, stage.bottom - basin}, {stage.right, stage.bottom - basin}, solid, std::max(1.0f, stage.scale));
    const float width = std::max(1.2f * stage.scale, stage.unit() * 0.007f);
    for (const auto& p : scene.particles) {
        const D2D1_POINT_2F head = stage.at(p.x, p.y);
        if (p.kind) {
            solid->SetColor(colors.at(p.tone, 0.8f * (1.0f - p.age / p.life)));
            t->FillEllipse(D2D1::Ellipse(head, width * 0.5f, width * 0.5f), solid);
            continue;
        }
        solid->SetColor(colors.at(p.tone, 0.85f));
        t->DrawLine(stage.at(p.x - p.vx * 0.03f, p.y - p.vy * 0.03f), head, solid, width * p.size);
        if (std::abs(p.vy) < 0.25f) {
            solid->SetColor(colors.highlight(0.6f * (1.0f - std::abs(p.vy) / 0.25f)));
            t->FillEllipse(D2D1::Ellipse(head, width * 0.45f, width * 0.45f), solid);
        }
    }
    for (int j = 0; j < kJets; ++j) {
        const float v = GroupLevel(a, j, kJets), tone = (j + 0.5f) / kJets;
        solid->SetColor(colors.at(tone, 0.25f + 0.5f * v));
        t->FillEllipse(D2D1::Ellipse(stage.at(tone, 0.0f), (3.0f + 6.0f * v) * stage.scale, (1.5f + 3.0f * v) * stage.scale), solid);
    }
}

ComPtr<ID2D1PathGeometry> Polygon(const D2D1_POINT_2F* points, size_t count) {
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (count < 3 || FAILED(State().d2d->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return nullptr;
    sink->BeginFigure(points[0], D2D1_FIGURE_BEGIN_FILLED);
    for (size_t i = 1; i < count; ++i) sink->AddLine(points[i]);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    return SUCCEEDED(sink->Close()) ? path : nullptr;
}

// Pseudo-random value in 0..1 that depends only on the two indices.
float Hash(int a, int b) {
    const float v = std::sin(static_cast<float>(a) * 12.9898f + static_cast<float>(b) * 78.233f) * 43758.5453f;
    return v - std::floor(v);
}

// Brilliant-cut gem seen from the side, in half-widths of its girdle (y grows downward). Each facet follows one of five
// band groups, from the bass in the middle of the crown to the treble on the outer facets; rays leave it with the spectrum.
void DrawDiamond(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    static constexpr D2D1_POINT_2F corners[] = {{-0.5f, 0.0f}, {-0.17f, 0.0f}, {0.17f, 0.0f}, {0.5f, 0.0f}, {-1.0f, 0.42f},
                                                {-0.55f, 0.42f}, {0.0f, 0.42f}, {0.55f, 0.42f}, {1.0f, 0.42f}, {0.0f, 1.37f}};
    struct Facet { int count; int corner[4]; int group; };
    static constexpr Facet facets[] = {{3, {4, 0, 5}, 4}, {4, {0, 1, 6, 5}, 2}, {3, {1, 2, 6}, 0}, {4, {2, 3, 7, 6}, 2}, {3, {8, 3, 7}, 4},
                                       {3, {4, 5, 9}, 3}, {3, {5, 6, 9}, 1}, {3, {6, 7, 9}, 1}, {3, {7, 8, 9}, 3}};
    constexpr int groups = 5, crown = 5, rays = 32;
    auto& s = State();
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const float half = std::min(stage.width() * 0.4f, stage.height() * 0.62f) * (1.0f + 0.05f * a.bass);
    const D2D1_POINT_2F c = stage.at(0.5f, 0.5f);
    const float bob = std::sin(time * 1.1f) * stage.height() * 0.012f;
    const auto at = [&](D2D1_POINT_2F p) { return D2D1::Point2F(c.x + p.x * half, c.y + bob + (p.y - 0.685f) * half); };
    const float line = std::max(1.0f, 1.3f * stage.scale);
    for (int k = 0; k < rays; ++k) {
        const int band = k < rays / 2 ? k : rays - 1 - k; // mirrored: the left and right rays move together
        const float v = GroupLevel(a, band, rays / 2);
        if (v < 0.05f) continue;
        const float angle = (k + 0.5f) * 2 * kPi / rays + time * 0.08f, cs = std::cos(angle), sn = std::sin(angle);
        const float start = half * 1.04f / std::sqrt(cs * cs + sn * sn / 0.52f); // the gem's outline is about 2 x 1.4 half-widths
        const float length = half * (0.12f + 0.8f * v);
        const D2D1_POINT_2F from{c.x + cs * start, c.y + bob + sn * start}, to{c.x + cs * (start + length), c.y + bob + sn * (start + length)};
        const D2D1_COLOR_F color = colors.at(band / (rays / 2 - 1.0f));
        if (s.detail.glow) {
            solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.08f + 0.1f * v));
            t->DrawLine(from, to, solid, std::max(3.0f * stage.scale, half * 0.09f * (0.4f + v)));
        }
        solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.25f + 0.6f * v));
        t->DrawLine(from, to, solid, std::max(stage.scale, half * 0.03f * (0.5f + v)));
    }
    for (size_t f = 0; f < std::size(facets); ++f) {
        const Facet& facet = facets[f];
        D2D1_POINT_2F points[4]{};
        for (int i = 0; i < facet.count; ++i) points[i] = at(corners[facet.corner[i]]);
        const auto path = Polygon(points, static_cast<size_t>(facet.count));
        if (!path) continue;
        const float v = GroupLevel(a, facet.group, groups);
        const float sheen = std::pow(std::max(0.0f, std::sin(time * 1.7f - static_cast<float>(f) * 0.8f)), 8.0f); // a glint sweeping the facets
        const D2D1_COLOR_F color = colors.at(facet.group / (groups - 1.0f));
        solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, std::min(1.0f, (f < crown ? 0.2f : 0.12f) + 0.55f * v + 0.3f * sheen)));
        t->FillGeometry(path.Get(), solid);
        solid->SetColor(colors.highlight(0.3f + 0.4f * v));
        t->DrawGeometry(path.Get(), solid, line, s.round.Get());
    }
    solid->SetColor(colors.highlight(0.8f));
    t->DrawLine(at(corners[4]), at(corners[8]), solid, 1.6f * line);
    constexpr int sparkles = 5, vertex[sparkles] = {0, 3, 4, 8, 9}, band[sparkles] = {6, 18, 30, 42, 54};
    for (int i = 0; i < sparkles; ++i) {
        const float twinkle = std::max(0.0f, std::sin(time * (2.0f + 0.7f * i) + 1.7f * i));
        const float glint = std::min(1.0f, 0.5f * std::pow(twinkle, 8.0f) + 0.8f * a.peak[band[i]]);
        if (glint < 0.12f) continue;
        const D2D1_POINT_2F p = at(corners[vertex[i]]);
        const float size = half * (0.05f + 0.13f * glint);
        solid->SetColor(colors.highlight(glint));
        t->DrawLine({p.x - size, p.y}, {p.x + size, p.y}, solid, line);
        t->DrawLine({p.x, p.y - size}, {p.x, p.y + size}, solid, line);
        t->FillEllipse(D2D1::Ellipse(p, size * 0.2f, size * 0.2f), solid);
    }
}

// Mirror ball hung from the top: its tiles catch the light as it turns, and spots follow the spectrum around the stage.
void DrawDiscoBall(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    constexpr int spots = 30, rows = 10, columns = 20;
    auto& s = State();
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const D2D1_POINT_2F c = stage.at(0.5f, 0.5f);
    const float radius = std::min(stage.unit() * 0.28f, stage.width() * 0.25f) * (1.0f + 0.03f * a.bass);
    for (int i = 0; i < spots; ++i) {
        const float v = a.level[i * kBands / spots];
        const float turn = time * 0.28f + static_cast<float>(i) * 2.399963f; // golden angle: the spots spread evenly
        const float reach = 0.3f + 0.7f * std::fmod(static_cast<float>(i) * 0.381966f, 1.0f);
        const D2D1_POINT_2F p{c.x + std::cos(turn) * reach * stage.width() * 0.5f, c.y + std::sin(turn) * reach * stage.height() * 0.5f};
        const D2D1_COLOR_F color = colors.at(i / (spots - 1.0f));
        const float size = (0.014f + 0.03f * v) * stage.unit(), alpha = 0.3f + 0.7f * v;
        if (s.detail.glow) {
            if (v > 0.2f) {
                solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.04f + 0.12f * v));
                t->DrawLine(c, p, solid, std::max(1.0f, stage.scale));
            }
            solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.12f * alpha));
            t->FillEllipse(D2D1::Ellipse(p, size * 2.4f, size * 1.7f), solid);
        }
        solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.7f * alpha));
        t->FillEllipse(D2D1::Ellipse(p, size, size * 0.7f), solid);
        if (v > 0.3f) {
            solid->SetColor(colors.highlight(v));
            t->FillEllipse(D2D1::Ellipse(p, size * 0.4f, size * 0.28f), solid);
        }
    }
    solid->SetColor(colors.highlight(0.55f));
    t->DrawLine({c.x, 0.0f}, {c.x, c.y - radius}, solid, std::max(1.0f, 1.6f * stage.scale));
    const Tint body = colors.tint(0.5f);
    solid->SetColor(Hsv(body.h, body.s * 0.4f, 0.14f));
    t->FillEllipse(D2D1::Ellipse(c, radius, radius), solid);
    const float step = 2 * kPi / columns, grout = std::max(0.5f, 0.7f * stage.scale);
    for (int r = 0; r < rows; ++r) {
        const float low = -kPi / 2 + r * kPi / rows, high = low + kPi / rows, lat = (low + high) / 2, ring = std::cos(lat);
        for (int j = 0; j < columns; ++j) {
            const float first = std::remainder(j * step + time * 0.45f, 2 * kPi); // tile start longitude, facing the viewer at 0
            const float from = std::max(first, -kPi / 2), to = std::min(first + step, kPi / 2);
            if (to - from < 0.05f) continue; // on the back side
            const float x0 = c.x + radius * ring * std::sin(from) + grout, x1 = c.x + radius * ring * std::sin(to) - grout;
            const float y0 = c.y - radius * std::sin(high) + grout, y1 = c.y - radius * std::sin(low) - grout;
            if (x1 <= x0 || y1 <= y0) continue;
            const float mid = (from + to) / 2, h = Hash(r, j);
            // Diffuse light from the upper left: the tile normal times the light direction (-0.4, 0.5, 0.77).
            const float facing = std::clamp(ring * std::sin(mid) * -0.4f + std::sin(lat) * 0.5f + ring * std::cos(mid) * 0.77f, 0.0f, 1.0f);
            const float glint = std::pow(std::max(0.0f, std::sin(time * (1.3f + 2.2f * h) + 2 * kPi * h)), 10.0f);
            const float light = std::min(1.0f, 0.12f + 0.55f * facing * (0.6f + 0.4f * h) + 0.15f * a.bass * h);
            const D2D1_COLOR_F tone = colors.at(h);
            solid->SetColor(D2D1::ColorF((tone.r * 0.65f + 0.35f) * light, (tone.g * 0.65f + 0.35f) * light, (tone.b * 0.65f + 0.35f) * light));
            const D2D1_RECT_F tile = D2D1::RectF(x0, y0, x1, y1);
            t->FillRectangle(tile, solid);
            if (glint > 0.05f) {
                solid->SetColor(colors.highlight(glint));
                t->FillRectangle(tile, solid);
            }
        }
    }
    solid->SetColor(colors.highlight(0.5f));
    t->DrawEllipse(D2D1::Ellipse(c, radius, radius), solid, std::max(1.0f, 1.2f * stage.scale));
}

// Three rings of petals turning against each other; the ring of each band group (bass inside, treble outside) swells with it.
void DrawKaleidoscope(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    constexpr int rings = 3, petals = 10;
    constexpr float distance[rings] = {0.16f, 0.42f, 0.7f}, reach[rings] = {0.12f, 0.14f, 0.12f}, swell[rings] = {0.2f, 0.14f, 0.12f},
                    width[rings] = {0.07f, 0.06f, 0.045f};
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const D2D1_POINT_2F c = stage.at(0.5f, 0.5f);
    const float radius = stage.unit() * 0.5f, line = std::max(1.0f, 1.2f * stage.scale);
    for (int k = rings - 1; k >= 0; --k) {
        const float v = GroupLevel(a, k, rings);
        const D2D1_COLOR_F color = colors.at(k / (rings - 1.0f));
        const float turn = (k % 2 ? -1.0f : 1.0f) * time * (14.0f + 5.0f * k) + (k % 2 ? 180.0f / petals : 0.0f); // degrees
        const D2D1_ELLIPSE petal = D2D1::Ellipse({c.x + distance[k] * radius, c.y}, (reach[k] + swell[k] * v) * radius,
                                                 width[k] * radius * (0.7f + 0.8f * v));
        for (int i = 0; i < petals; ++i) {
            t->SetTransform(D2D1::Matrix3x2F::Rotation(turn + i * 360.0f / petals, c));
            solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.22f + 0.5f * v));
            t->FillEllipse(petal, solid);
            solid->SetColor(colors.highlight(0.35f + 0.4f * v));
            t->DrawEllipse(petal, solid, line);
        }
    }
    t->SetTransform(D2D1::Matrix3x2F::Identity());
    auto* glow = surface.lights[0].Get();
    const float core = radius * (0.2f + 0.08f * a.bass);
    glow->SetCenter(c);
    glow->SetRadiusX(core);
    glow->SetRadiusY(core);
    glow->SetOpacity(0.4f + 0.5f * a.bass);
    t->FillEllipse(D2D1::Ellipse(c, core, core), glow);
}

void DrawStarfield(Surface& surface, const Scene& scene, const Analyzer& a, const Colors& colors, const Stage& stage) {
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const D2D1_POINT_2F c = stage.at(0.5f, 0.5f);
    const float reach = std::hypot(stage.width(), stage.height()) * 0.5f;
    auto* glow = surface.lights[0].Get();
    const float core = stage.unit() * (0.18f + 0.12f * a.bass);
    glow->SetCenter(c);
    glow->SetRadiusX(core);
    glow->SetRadiusY(core);
    glow->SetOpacity(0.2f + 0.5f * a.bass);
    t->FillEllipse(D2D1::Ellipse(c, core, core), glow);
    for (const auto& p : scene.particles) {
        const float cs = std::cos(p.angle), sn = std::sin(p.angle);
        const D2D1_POINT_2F head{c.x + cs * p.x * reach, c.y + sn * p.x * reach}, tail{c.x + cs * p.y * reach, c.y + sn * p.y * reach};
        const float closeness = std::clamp(p.x / 0.5f, 0.0f, 1.0f); // brighter and thicker as it comes closer
        solid->SetColor(p.size > 1.25f ? colors.highlight(0.3f + 0.7f * closeness) : colors.at(p.tone, 0.25f + 0.75f * closeness));
        t->DrawLine(tail, head, solid, std::max(0.8f * stage.scale, (0.8f + 2.4f * closeness) * p.size * stage.scale));
    }
}

void DrawFireworks(Surface& surface, const Scene& scene, const Analyzer& a, const Colors& colors, const Stage& stage) {
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const float width = std::max(1.2f * stage.scale, stage.unit() * 0.006f), unit = stage.unit();
    for (const auto& p : scene.particles) {
        D2D1_POINT_2F head = stage.at(p.x, p.y);
        if (p.kind == 1) { // rocket
            solid->SetColor(colors.at(p.tone, 0.9f));
            t->DrawLine(stage.at(p.x - p.vx * 0.04f, p.y - p.vy * 0.04f), head, solid, width * 1.3f);
            continue;
        }
        head.x += p.dx * unit;
        head.y -= p.dy * unit;
        const float f = std::clamp(p.age / p.life, 0.0f, 1.0f);
        if (p.kind == 2) { // flash of the burst
            const float radius = unit * (0.05f + 0.16f * f);
            solid->SetColor(colors.highlight(0.4f * (1.0f - f)));
            t->FillEllipse(D2D1::Ellipse(head, radius, radius), solid);
            continue;
        }
        solid->SetColor(colors.at(p.tone, std::min(1.0f, 1.5f * (1.0f - f) * (1.0f - f) + 0.1f)));
        t->DrawLine({head.x - p.vx * 0.05f * unit, head.y + p.vy * 0.05f * unit}, head, solid, width * p.size);
    }
    const Side ground{stage.bottom, -1.0f, stage.height()};
    DrawEqLine(surface, a, colors, stage.left, stage.right, ground, stage.height() * 0.16f, VisualizerPlacement::Bottom,
               stage.scale, 0.4f);
}

// Glowing blobs drifting slowly: each follows one band group and swells with it.
void DrawLavaLamp(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    constexpr int blobs = 9;
    struct Shell { float size, alpha; };
    static constexpr Shell shells[] = {{1.0f, 0.1f}, {0.78f, 0.16f}, {0.56f, 0.26f}, {0.34f, 0.45f}};
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const bool soft = State().detail.glow;
    solid->SetColor(colors.at(0.0f, 0.18f + 0.25f * a.bass));
    t->FillRectangle(D2D1::RectF(stage.left, stage.bottom - 0.05f * stage.height(), stage.right, stage.bottom), solid);
    for (int i = 0; i < blobs; ++i) {
        const float k = static_cast<float>(i), v = GroupLevel(a, i, blobs);
        const D2D1_POINT_2F c = stage.at(0.5f + 0.4f * std::sin(time * (0.09f + 0.031f * k) + 1.9f * k),
                                         0.5f + 0.4f * std::sin(time * (0.12f + 0.02f * k) + 2.3f * k));
        const float radius = stage.unit() * (0.09f + 0.02f * static_cast<float>(i % 3) + 0.16f * v);
        const D2D1_COLOR_F color = colors.at(k / (blobs - 1.0f));
        for (const Shell& shell : shells) {
            if (!soft && shell.size > 0.9f) continue;
            solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, shell.alpha));
            t->FillEllipse(D2D1::Ellipse(c, radius * shell.size, radius * shell.size * 1.15f), solid);
        }
        solid->SetColor(colors.highlight(0.3f + 0.5f * v));
        t->FillEllipse(D2D1::Ellipse(c, radius * 0.16f, radius * 0.18f), solid);
    }
}

// Plasma globe: filaments crawl from the electrode to the glass, one per band group, and flare with the music.
void DrawPlasmaBall(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    constexpr int arms = 16, steps = 10;
    auto& s = State();
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const float radius = std::min(stage.height() * 0.42f, stage.width() * 0.4f), line = std::max(1.0f, 1.3f * stage.scale);
    const D2D1_POINT_2F c{stage.left + stage.width() / 2, stage.top + stage.height() * 0.04f + radius};
    const D2D1_ROUNDED_RECT foot = D2D1::RoundedRect(
        D2D1::RectF(c.x - radius * 0.5f, c.y + radius * 0.96f, c.x + radius * 0.5f, std::max(stage.bottom, c.y + radius)), radius * 0.06f,
        radius * 0.06f);
    solid->SetColor(D2D1::ColorF(0.05f, 0.05f, 0.08f));
    t->FillRoundedRectangle(foot, solid);
    solid->SetColor(colors.highlight(0.3f));
    t->DrawRoundedRectangle(foot, solid, line);
    solid->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.02f, 0.55f));
    t->FillEllipse(D2D1::Ellipse(c, radius, radius), solid);
    const auto light = [&](ID2D1RadialGradientBrush* glow, float reach, float opacity) {
        glow->SetCenter(c);
        glow->SetRadiusX(reach);
        glow->SetRadiusY(reach);
        glow->SetOpacity(opacity);
        t->FillEllipse(D2D1::Ellipse(c, reach, reach), glow);
    };
    light(surface.lights[2].Get(), radius, 0.25f + 0.5f * a.bass);
    const float tick = time * 13.0f, blend = tick - std::floor(tick);
    const int frame = static_cast<int>(std::floor(tick)) % 997;
    for (int i = 0; i < arms; ++i) {
        const float v = GroupLevel(a, i, arms), angle = 2 * kPi * i / arms + 0.45f * std::sin(time * 0.35f + 1.7f * i);
        const float cs = std::cos(angle), sn = std::sin(angle), length = radius * (0.7f + 0.27f * std::min(1.0f, 1.6f * v));
        const float wander = radius * (0.05f + 0.1f * v);
        const D2D1_COLOR_F color = colors.at((i + 0.5f) / arms);
        D2D1_POINT_2F points[steps + 1];
        points[0] = c;
        for (int j = 1; j <= steps; ++j) { // jagged path: the noise changes 13 times a second, blended in between
            const float f = static_cast<float>(j) / steps;
            const float noise = (1.0f - blend) * Hash(i * 53 + j, frame) + blend * Hash(i * 53 + j, frame + 1) - 0.5f;
            const float aside = noise * 2.0f * wander * std::sin(kPi * f);
            points[j] = {c.x + cs * f * length - sn * aside, c.y + sn * f * length + cs * aside};
        }
        const auto strokes = [&](float width, D2D1_COLOR_F tone) {
            solid->SetColor(tone);
            for (int j = 0; j < steps; ++j) t->DrawLine(points[j], points[j + 1], solid, width, s.round.Get());
        };
        if (s.detail.glow) strokes(std::max(3.0f * stage.scale, radius * 0.07f * (0.5f + v)), D2D1::ColorF(color.r, color.g, color.b, 0.07f + 0.13f * v));
        strokes(std::max(stage.scale, radius * 0.014f * (0.6f + v)), D2D1::ColorF(color.r, color.g, color.b, 0.35f + 0.65f * std::min(1.0f, 1.3f * v)));
        if (v > 0.35f) strokes(std::max(0.8f * stage.scale, radius * 0.005f), colors.highlight(0.4f + 0.6f * v));
        const float spot = radius * (0.02f + 0.04f * v);
        solid->SetColor(colors.highlight(0.25f + 0.6f * v));
        t->FillEllipse(D2D1::Ellipse(points[steps], spot, spot), solid);
    }
    const float core = radius * (0.09f + 0.04f * a.bass);
    light(surface.lights[1].Get(), core * 4.0f, 0.4f + 0.5f * a.bass);
    solid->SetColor(colors.highlight(0.9f));
    t->FillEllipse(D2D1::Ellipse(c, core, core), solid);
    solid->SetColor(colors.highlight(0.35f));
    t->DrawEllipse(D2D1::Ellipse(c, radius, radius), solid, line);
    const D2D1_POINT_2F glint{c.x - radius * 0.5f, c.y - radius * 0.5f};
    t->SetTransform(D2D1::Matrix3x2F::Rotation(-35.0f, glint));
    solid->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.1f));
    t->FillEllipse(D2D1::Ellipse(glint, radius * 0.22f, radius * 0.1f), solid);
    t->SetTransform(D2D1::Matrix3x2F::Identity());
}

// Two loudspeakers: the woofer pumps and sends pressure rings out with the bass, the tweeter shimmers with the treble.
void DrawSpeaker(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const float height = stage.height() * 0.94f, width = std::min(height * 0.62f, stage.width() * 0.4f);
    const float line = std::max(1.0f, 1.3f * stage.scale), treble = GroupLevel(a, 4, 5), bass = a.bass;
    const auto disc = [&](D2D1_POINT_2F center, float radius, D2D1_COLOR_F color, float stroke = 0.0f) {
        solid->SetColor(color);
        if (stroke > 0.0f) t->DrawEllipse(D2D1::Ellipse(center, radius, radius), solid, stroke);
        else t->FillEllipse(D2D1::Ellipse(center, radius, radius), solid);
    };
    for (int side = 0; side < 2; ++side) {
        const D2D1_POINT_2F c = stage.at(side ? 0.74f : 0.26f, 0.5f);
        const D2D1_ROUNDED_RECT body = D2D1::RoundedRect(
            D2D1::RectF(c.x - width / 2, c.y - height / 2, c.x + width / 2, c.y + height / 2), width * 0.07f, width * 0.07f);
        solid->SetColor(D2D1::ColorF(0.04f, 0.04f, 0.06f));
        t->FillRoundedRectangle(body, solid);
        solid->SetColor(colors.highlight(0.28f));
        t->DrawRoundedRectangle(body, solid, line);
        const D2D1_POINT_2F woofer{c.x, c.y + height * 0.14f}, tweeter{c.x, c.y - height * 0.3f};
        const float rim = std::min(width * 0.42f, height * 0.3f);
        for (int k = 0; k < 3; ++k) {
            const float phase = std::fmod(time * 0.9f + k / 3.0f + side * 0.17f, 1.0f);
            disc(woofer, rim * (1.0f + 0.55f * phase), colors.at(0.0f, 0.5f * (1.0f - phase) * (0.1f + bass)), line * 1.5f);
        }
        disc(woofer, rim * 1.12f, D2D1::ColorF(0.1f, 0.1f, 0.12f));
        disc(woofer, rim * 1.12f, colors.highlight(0.35f), line);
        disc(woofer, rim * (1.0f + 0.04f * bass), D2D1::ColorF(0.02f, 0.02f, 0.03f));
        for (int k = 0; k < 3; ++k)
            disc(woofer, rim * (0.88f - 0.22f * k) * (1.0f + 0.05f * bass * (k + 1)), colors.at(k / 4.0f, 0.2f + 0.6f * bass), line * (1.6f - 0.3f * k));
        disc(woofer, rim * (0.3f + 0.1f * bass), colors.at(0.0f, 0.6f + 0.4f * bass));
        disc(woofer, rim * (0.3f + 0.1f * bass), colors.highlight(0.4f + 0.6f * bass), line);
        disc(tweeter, width * 0.17f, D2D1::ColorF(0.1f, 0.1f, 0.12f));
        disc(tweeter, width * 0.12f * (1.0f + 0.12f * treble), colors.at(1.0f, 0.25f + 0.75f * treble));
        disc(tweeter, width * 0.17f, colors.highlight(0.3f + 0.5f * treble), line);
        disc({c.x, c.y + height * 0.44f}, width * 0.018f, colors.highlight(0.4f + 0.6f * a.energy));
    }
}

// Square rings rush toward the viewer down a tunnel; each thickens with the band that matches its depth (bass up close).
void DrawTunnel(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    constexpr int rings = 20;
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const D2D1_POINT_2F c = stage.at(0.5f, 0.5f);
    const float reach = std::hypot(stage.width(), stage.height()) * 0.5f * (1.0f + 0.06f * a.bass);
    auto* glow = surface.lights[0].Get();
    const float core = reach * (0.16f + 0.1f * a.bass);
    glow->SetCenter(c);
    glow->SetRadiusX(core);
    glow->SetRadiusY(core);
    glow->SetOpacity(0.3f + 0.5f * a.bass);
    t->FillEllipse(D2D1::Ellipse(c, core, core), glow);
    for (int i = 0; i < rings; ++i) {
        const float z = std::fmod(time * 0.32f + static_cast<float>(i) / rings, 1.0f); // 0 far, 1 near
        const float half = reach * std::pow(z, 2.4f) * 0.7071f;
        if (half < 2.0f) continue;
        const float v = a.level[static_cast<size_t>((1.0f - z) * (kBands - 1))];
        solid->SetColor(i % 5 == 0 ? colors.highlight(0.15f + 0.6f * z) : colors.at(1.0f - z, 0.12f + 0.6f * z * (0.35f + 0.65f * v)));
        t->SetTransform(D2D1::Matrix3x2F::Rotation(28.0f * time + 80.0f * z, c));
        t->DrawRectangle(D2D1::RectF(c.x - half, c.y - half, c.x + half, c.y + half), solid,
                         std::max(stage.scale, (0.8f + 8.0f * v) * z * 1.6f * stage.scale));
    }
    t->SetTransform(D2D1::Matrix3x2F::Identity());
}

// Three analog meters, one per third of the spectrum: the needle swings with the level and the red lamp catches the peaks.
void DrawVuMeters(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage) {
    constexpr int meters = 3, ticks = 11, arc = 24;
    constexpr float sweep = 0.9f, redFrom = 0.72f; // half-angle in radians; where the scale turns red
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const int per = kBands / meters;
    const float w = std::min(stage.width() / (meters + 0.3f), stage.height() * 0.95f / 0.72f), h = w * 0.72f;
    const float gap = (stage.width() - meters * w) / (meters + 1), top = stage.top + (stage.height() - h) / 2, scale = stage.scale;
    const D2D1_COLOR_F ink = D2D1::ColorF(0.1f, 0.1f, 0.12f);
    for (int m = 0; m < meters; ++m) {
        const float left = stage.left + gap * (m + 1) + w * m;
        const float v = *std::max_element(a.level.begin() + m * per, a.level.begin() + (m + 1) * per);
        const float crest = *std::max_element(a.peak.begin() + m * per, a.peak.begin() + (m + 1) * per);
        const D2D1_ROUNDED_RECT plate = D2D1::RoundedRect(D2D1::RectF(left, top, left + w, top + h), w * 0.05f, w * 0.05f);
        solid->SetColor(ColorOf({colors.accent.h, colors.accent.s * 0.25f, 0.78f + 0.18f * v})); // the face is lit from behind
        t->FillRoundedRectangle(plate, solid);
        solid->SetColor(D2D1::ColorF(0.06f, 0.05f, 0.05f));
        t->DrawRoundedRectangle(plate, solid, 2.0f * scale);
        const D2D1_POINT_2F pivot{left + w / 2, top + h * 0.9f};
        const float radius = h * 0.74f;
        const auto polar = [&](float angle, float r) { return D2D1::Point2F(pivot.x + std::sin(angle) * r, pivot.y - std::cos(angle) * r); };
        for (int k = 0; k < arc; ++k) {
            solid->SetColor(static_cast<float>(k + 1) / arc > redFrom ? colors.at(1.0f) : ink);
            t->DrawLine(polar((2.0f * k / arc - 1.0f) * sweep, radius), polar((2.0f * (k + 1) / arc - 1.0f) * sweep, radius), solid,
                        std::max(1.0f, 1.6f * scale));
        }
        for (int k = 0; k < ticks; ++k) {
            const float f = static_cast<float>(k) / (ticks - 1), angle = (2 * f - 1) * sweep;
            const bool major = k % 5 == 0;
            solid->SetColor(f > redFrom ? colors.at(1.0f) : ink);
            t->DrawLine(polar(angle, radius * (major ? 0.84f : 0.9f)), polar(angle, radius), solid, std::max(1.0f, (major ? 2.2f : 1.3f) * scale));
        }
        const D2D1_POINT_2F tip = polar((2 * std::clamp(std::pow(v, 0.75f), 0.0f, 1.0f) - 1) * sweep, radius * 0.96f);
        solid->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f));
        t->DrawLine({pivot.x + 2 * scale, pivot.y + 2 * scale}, {tip.x + 2 * scale, tip.y + 2 * scale}, solid, std::max(1.5f, 2.0f * scale));
        solid->SetColor(ink);
        t->DrawLine(pivot, tip, solid, std::max(1.5f, 2.0f * scale));
        t->FillEllipse(D2D1::Ellipse(pivot, h * 0.05f, h * 0.05f), solid);
        solid->SetColor(crest > 0.9f ? colors.highlight(1.0f) : colors.at(1.0f, 0.25f));
        t->FillEllipse(D2D1::Ellipse({left + w * 0.88f, top + h * 0.14f}, h * 0.045f, h * 0.045f), solid);
    }
}

// A record turning on its deck: grooves ripple with the bands, the label throbs with the bass, the tonearm rides the edge.
void DrawVinyl(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    constexpr int grooves = 16;
    auto& s = State();
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const float radius = std::min(stage.height() * 0.47f, stage.width() * 0.3f), line = std::max(1.0f, stage.scale);
    const D2D1_POINT_2F c = stage.at(0.4f, 0.5f);
    auto* glow = surface.lights[0].Get();
    glow->SetCenter(c);
    glow->SetRadiusX(radius * 1.35f);
    glow->SetRadiusY(radius * 1.35f);
    glow->SetOpacity(0.2f + 0.5f * a.bass);
    t->FillEllipse(D2D1::Ellipse(c, radius * 1.35f, radius * 1.35f), glow);
    solid->SetColor(D2D1::ColorF(0.025f, 0.025f, 0.035f));
    t->FillEllipse(D2D1::Ellipse(c, radius, radius), solid);
    for (int j = 0; j < grooves; ++j) {
        const float f = static_cast<float>(j) / (grooves - 1), v = a.level[static_cast<size_t>(f * (kBands - 1))];
        const float ring = radius * (0.38f + 0.58f * f) + radius * 0.02f * v;
        solid->SetColor(colors.at(f, 0.12f + 0.55f * v));
        t->DrawEllipse(D2D1::Ellipse(c, ring, ring), solid, line * (0.7f + 0.8f * v));
    }
    for (const float middle : {0.45f, 3.6f}) { // two fixed reflections of the room lights
        const D2D1_POINT_2F wedge[] = {c, {c.x + std::cos(middle - 0.2f) * radius, c.y - std::sin(middle - 0.2f) * radius},
                                       {c.x + std::cos(middle + 0.2f) * radius, c.y - std::sin(middle + 0.2f) * radius}};
        const auto path = Polygon(wedge, 3);
        if (!path) continue;
        solid->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f));
        t->FillGeometry(path.Get(), solid);
    }
    const float label = radius * (0.3f + 0.03f * a.bass), turn = time * 3.49f; // 33 1/3 rpm
    solid->SetColor(colors.at(0.5f, 0.95f));
    t->FillEllipse(D2D1::Ellipse(c, label, label), solid);
    solid->SetColor(colors.highlight(0.8f));
    for (int k = 0; k < 3; ++k) {
        const float angle = turn + k * 2.0944f;
        t->FillEllipse(D2D1::Ellipse({c.x + std::cos(angle) * label * 0.6f, c.y + std::sin(angle) * label * 0.6f}, label * 0.1f, label * 0.1f), solid);
    }
    solid->SetColor(D2D1::ColorF(0.03f, 0.03f, 0.04f));
    t->FillEllipse(D2D1::Ellipse(c, radius * 0.03f, radius * 0.03f), solid);
    solid->SetColor(colors.highlight(0.3f));
    t->DrawEllipse(D2D1::Ellipse(c, radius, radius), solid, line);
    const D2D1_POINT_2F pivot = stage.at(0.86f, 0.86f), stylus{c.x + radius * 0.66f, c.y + radius * (0.05f + 0.01f * a.bass)};
    const D2D1_POINT_2F shell{stylus.x + (pivot.x - stylus.x) * 0.1f, stylus.y + (pivot.y - stylus.y) * 0.1f};
    solid->SetColor(D2D1::ColorF(0.7f, 0.7f, 0.76f));
    t->DrawLine(pivot, shell, solid, std::max(2.0f * stage.scale, radius * 0.04f), s.round.Get());
    solid->SetColor(colors.highlight(0.9f));
    t->DrawLine(shell, stylus, solid, std::max(3.0f * stage.scale, radius * 0.07f), s.round.Get());
    solid->SetColor(D2D1::ColorF(0.12f, 0.12f, 0.15f));
    t->FillEllipse(D2D1::Ellipse(pivot, radius * 0.11f, radius * 0.11f), solid);
    solid->SetColor(colors.highlight(0.5f));
    t->DrawEllipse(D2D1::Ellipse(pivot, radius * 0.11f, radius * 0.11f), solid, line);
}

// Northern lights over a mountain ridge: one curtain per band group, each strip rising with its band.
void DrawAurora(Surface& surface, const Analyzer& a, const Colors& colors, const Stage& stage, float time) {
    constexpr int curtains = 3, strips = 48, peaks = 16, stars = 40;
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    for (int i = 0; i < stars; ++i) {
        const float twinkle = 0.5f + 0.5f * std::sin(time * (0.8f + Hash(i, 3)) + 6.0f * Hash(i, 4)), size = (0.7f + 0.8f * Hash(i, 5)) * stage.scale;
        solid->SetColor(colors.highlight(0.2f + 0.6f * twinkle));
        t->FillEllipse(D2D1::Ellipse(stage.at(Hash(i, 1), 0.3f + 0.7f * Hash(i, 2)), size, size), solid);
    }
    const float half = stage.width() / strips * 0.5f + 0.5f;
    for (int layer = 0; layer < curtains; ++layer) {
        const D2D1_COLOR_F color = colors.at(layer / (curtains - 1.0f));
        const D2D1_GRADIENT_STOP stops[] = {{0.0f, D2D1::ColorF(color.r, color.g, color.b, 0.0f)},
                                            {0.7f, D2D1::ColorF(color.r, color.g, color.b, 0.28f)},
                                            {1.0f, D2D1::ColorF(color.r, color.g, color.b, 0.7f)}};
        ComPtr<ID2D1GradientStopCollection> collection;
        ComPtr<ID2D1LinearGradientBrush> brush;
        if (FAILED(t->CreateGradientStopCollection(stops, 3, &collection)) ||
            FAILED(t->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, 0}, {0, 1}), collection.Get(), &brush)))
            continue;
        const float group = GroupLevel(a, layer, curtains);
        for (int k = 0; k < strips; ++k) {
            const float u = static_cast<float>(k) / (strips - 1), v = 0.5f * group + 0.5f * a.level[static_cast<size_t>(k * kBands / strips)];
            const float lower = stage.top + stage.height() * (0.7f - 0.1f * layer) + stage.height() * 0.06f * std::sin(u * 5.0f + time * 0.4f + 1.7f * layer);
            const float rise = stage.height() * (0.12f + 0.45f * v) * (0.75f + 0.25f * std::sin(u * 11.0f + time * 0.7f + 2.0f * layer));
            const float x = stage.left + u * stage.width();
            brush->SetStartPoint({0, lower - rise});
            brush->SetEndPoint({0, lower});
            brush->SetOpacity(0.4f + 0.6f * v);
            t->FillRectangle(D2D1::RectF(x - half, lower - rise, x + half, lower), brush.Get());
        }
    }
    std::array<D2D1_POINT_2F, peaks + 3> ridge{};
    ridge[0] = {stage.left, stage.bottom};
    for (int i = 0; i <= peaks; ++i) ridge[static_cast<size_t>(i) + 1] = stage.at(static_cast<float>(i) / peaks, 0.04f + 0.14f * Hash(i, 9));
    ridge[peaks + 2] = {stage.right, stage.bottom};
    if (const auto path = Polygon(ridge.data(), ridge.size())) {
        solid->SetColor(D2D1::ColorF(0.01f, 0.012f, 0.03f, 0.96f));
        t->FillGeometry(path.Get(), solid);
    }
}

bool HasAmbientLights(VisualizerStyle style) {
    switch (style) {
    case VisualizerStyle::Disco:
    case VisualizerStyle::Circle:
    case VisualizerStyle::Mirror:
    case VisualizerStyle::EqLine:
    case VisualizerStyle::Waves:
    case VisualizerStyle::Laser:
    case VisualizerStyle::DiscoBall:
    case VisualizerStyle::Kaleidoscope:
    case VisualizerStyle::LavaLamp: return true;
    default: return false;
    }
}

void DrawLyrics(const View& view, ID2D1RenderTarget* t, ID2D1SolidColorBrush* solid, float w, float h, float bottomMargin, float time) {
    auto& s = State();
    karaoke::CaptionView caption;
    if (!s.write || !karaoke::Caption(caption, view.lyricsPreview)) return;
    lyricspaint::Draw({t, solid, s.write.Get(), w, h, bottomMargin, time, s.analyzer.bass, s.analyzer.energy, s.detail.glow},
                      {karaoke::LyricsTheme(), karaoke::LyricsMotion(), karaoke::LyricsHighlight()}, caption);
}

// UI-thread time of one frame: the governor reads the sum at the next tick of the clock.
struct FrameCost {
    const std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
    ~FrameCost() {
        auto& s = State();
        s.spentMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
        ++s.rendered;
        ++s.frames;
    }
};

void Render(View& view) {
    auto& s = State();
    if (view.failures >= kPresentGiveUp && GetTickCount64() < view.retryAt) return;
    if (view.surface.target && view.surface.software != s.software) view.surface.Reset(); // another view gave up on the adapter
    if (!EnsureSurface(view)) return;
    // Nothing to draw while the window is covered or the session is locked (the state is not reported on every adapter).
    if (static_cast<int>(view.surface.target->CheckWindowState()) & D2D1_WINDOW_STATE_OCCLUDED) return;
    const FrameCost cost;
    Advance();
    const Analyzer& a = s.analyzer;
    Surface& surface = view.surface;
    auto* t = surface.target.Get();
    auto* solid = surface.solid.Get();
    const float scale = GetDpiForWindow(view.hwnd) / 96.0f;
    const float time = std::chrono::duration<float>(std::chrono::steady_clock::now() - s.epoch).count();
    const VisualizerStyle style = CurrentVisualizerStyle();
    const VisualizerPalette palette = CurrentVisualizerPalette(style);
    // Hue rotation is quantized to 3-degree steps so the gradient brushes are rebuilt only when the step changes.
    const int step = palette.animated ? static_cast<int>(std::fmod(time * kHueSpeed, 360.0f) / 3.0f) : 0;
    const Colors colors = ColorsOf(palette, 3.0f * step);
    if (!PaintBrushes(surface, style, colors, s.paletteVersion, step)) return;
    t->BeginDraw();
    t->SetTransform(D2D1::Matrix3x2F::Identity());
    const D2D1_SIZE_F size = t->GetSize();
    const float w = size.width, h = size.height;
    surface.backdrop->SetStartPoint({0, 0});
    surface.backdrop->SetEndPoint({0, h});
    t->FillRectangle(D2D1::RectF(0, 0, w, h), surface.backdrop.Get());

    const bool anchored = VisualizerStyleUsesPlacement(style);
    const VisualizerPlacement where = anchored ? CurrentVisualizerPlacement() : VisualizerPlacement::Bottom;
    if (s.detail.glow && HasAmbientLights(style)) {
        for (size_t i = 0; i < surface.lights.size(); ++i) {
            auto* light = surface.lights[i].Get();
            const float k = static_cast<float>(i);
            const D2D1_POINT_2F center{w * (0.5f + 0.42f * std::sin(time * 0.31f + k * 2.1f)), h * (0.4f + 0.3f * std::cos(time * 0.23f + k * 1.7f))};
            const float radius = std::max(w, h) * (0.38f + 0.12f * a.bass);
            light->SetCenter(center);
            light->SetGradientOriginOffset({0, 0});
            light->SetRadiusX(radius);
            light->SetRadiusY(radius);
            light->SetOpacity(0.16f + 0.42f * a.bass);
            t->FillEllipse(D2D1::Ellipse(center, radius, radius), light);
        }
    }

    const float margin = (view.full ? 48.0f : 10.0f) * scale;
    const bool captioned = view.stand && !view.caption.empty();
    const float top = (view.full ? 90.0f : captioned ? 34.0f : view.panel || view.floating ? 10.0f : 28.0f) * scale;
    const float bottom = h - (view.full ? 60.0f : 10.0f) * scale;
    const float left = margin, right = w - margin;
    const float areaW = std::max(1.0f, right - left), areaH = std::max(1.0f, bottom - top);
    const float mid = top + areaH / 2;
    const float gap = std::max(1.0f, (view.full ? 3.0f : 1.0f) * scale);
    const float bar = std::max(1.0f, (areaW - gap * (kBands - 1)) / kBands);
    const Stage stage{left, top, left + areaW, top + areaH, scale};
    Side sides[2]{};
    const int sideCount = SidesOf(where, top, bottom, sides);
    switch (style) {
    case VisualizerStyle::Spectrum: {
        const float segment = std::max(3.0f, (view.full ? 7.0f : 4.0f) * scale), line = std::max(1.0f, scale);
        auto* ramp = surface.ramp.Get();
        for (int k = 0; k < sideCount; ++k) {
            const Side& side = sides[k];
            ramp->SetStartPoint({0, side.base});
            ramp->SetEndPoint({0, side.base + side.dir * side.extent});
            for (int i = 0; i < kBands; ++i) {
                const float x = left + i * (bar + gap);
                t->FillRectangle(Span(x, x + bar, side.base, side.dir, a.level[i] * side.extent), ramp);
            }
            for (float d = segment; d < side.extent; d += segment) { // LED gaps drawn with the backdrop gradient
                const float y = side.base + side.dir * d;
                t->FillRectangle(D2D1::RectF(left, y - line / 2, right, y + line / 2), surface.backdrop.Get());
            }
            solid->SetColor(colors.highlight(0.92f));
            for (int i = 0; i < kBands; ++i) {
                const float x = left + i * (bar + gap);
                t->FillRectangle(Span(x, x + bar, side.base + side.dir * a.peak[i] * side.extent, side.dir, 2 * scale), solid);
            }
        }
        break;
    }
    case VisualizerStyle::Disco: {
        const bool reflect = where != VisualizerPlacement::Center;
        Side floors[2] = {sides[0], sides[1]};
        if (reflect) { // the floor takes 78% of the height, its reflection the rest
            floors[0].extent = areaH * 0.78f;
            floors[0].base = where == VisualizerPlacement::Top ? bottom - floors[0].extent : top + floors[0].extent;
        }
        const float mirror = areaH - floors[0].extent - gap;
        for (int k = 0; k < sideCount; ++k) {
            const Side& side = floors[k];
            for (int i = 0; i < kBands; ++i) {
                const float x = left + i * (bar + gap);
                const float v = a.level[i] * side.extent;
                const D2D1_COLOR_F color = colors.at(i / (kBands - 1.0f));
                solid->SetColor(color);
                const float tip = std::min(bar, v) / 2;
                t->FillRoundedRectangle(D2D1::RoundedRect(Span(x, x + bar, side.base, side.dir, v), tip, tip), solid);
                t->FillRectangle(Span(x, x + bar, side.base, side.dir, v / 2), solid); // squares off the rounded base
                if (reflect) {
                    solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.22f));
                    t->FillRectangle(Span(x, x + bar, side.base - side.dir * gap, -side.dir, std::min(v * 0.32f, mirror)), solid);
                }
                solid->SetColor(colors.highlight(0.85f));
                const float py = side.base + side.dir * (a.peak[i] * side.extent + bar / 2);
                t->FillEllipse(D2D1::Ellipse({x + bar / 2, py}, bar / 2.6f, bar / 2.6f), solid);
            }
        }
        break;
    }
    case VisualizerStyle::Oscilloscope: {
        const bool centered = where == VisualizerPlacement::Center;
        const float waveMid = centered ? mid : where == VisualizerPlacement::Top ? bottom - areaH * 0.32f : top + areaH * 0.32f;
        const float waveHalf = areaH * (centered ? 0.42f : 0.28f);
        DrawEqLine(surface, a, colors, left, right, sides[0], sides[0].extent * (centered ? 0.75f : 0.4f), where, scale,
                   centered ? 0.45f : 0.75f);
        solid->SetColor(colors.at(0.5f, 0.16f));
        for (int k = -2; k <= 2; ++k)
            t->DrawLine({left, waveMid + k * waveHalf / 2}, {right, waveMid + k * waveHalf / 2}, solid, std::max(1.0f, scale));
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(s.d2d->CreatePathGeometry(&path)) && SUCCEEDED(path->Open(&sink))) {
            const float gain = std::min(a.waveGain, 4.0f) * waveHalf * 0.95f;
            const int skip = std::max(1, kWavePoints / std::max(2, s.detail.curve));
            const auto point = [&](int i) {
                return D2D1::Point2F(left + areaW * i / (kWavePoints - 1), waveMid - std::clamp(a.wave[i] * gain, -waveHalf, waveHalf));
            };
            sink->BeginFigure(point(0), D2D1_FIGURE_BEGIN_HOLLOW);
            for (int i = skip; i + skip < kWavePoints; i += skip) {
                const D2D1_POINT_2F p = point(i), q = point(i + skip);
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(p, D2D1::Point2F((p.x + q.x) / 2, (p.y + q.y) / 2)));
            }
            sink->AddLine(point(kWavePoints - 1));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(sink->Close())) {
                auto* gradient = surface.ramp.Get();
                gradient->SetStartPoint({left, 0});
                gradient->SetEndPoint({right, 0});
                const float widths[] = {11.0f, 5.0f, 2.2f}, opacities[] = {0.12f, 0.3f, 1.0f};
                for (int k = s.detail.glow ? 0 : 1; k < 3; ++k) {
                    gradient->SetOpacity(opacities[k]);
                    t->DrawGeometry(path.Get(), gradient, widths[k] * scale, s.round.Get());
                }
                gradient->SetOpacity(1.0f);
            }
        }
        break;
    }
    case VisualizerStyle::Mirror: {
        for (int i = 0; i < kBands; ++i) {
            const float x = left + i * (bar + gap);
            const float v = std::max(gap / 2, a.level[i] * areaH / 2);
            solid->SetColor(colors.at(i / (kBands - 1.0f), 0.95f));
            t->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, mid - v, x + bar, mid + v), bar / 3, bar / 3), solid);
            solid->SetColor(colors.highlight(0.7f));
            const float p = a.peak[i] * areaH / 2;
            t->FillRectangle(D2D1::RectF(x, mid - p - scale, x + bar, mid - p + scale), solid);
            t->FillRectangle(D2D1::RectF(x, mid + p - scale, x + bar, mid + p + scale), solid);
        }
        break;
    }
    case VisualizerStyle::Squares: {
        constexpr int columns = kBands / 2;
        const float pitch = areaW / columns, inset = std::max(0.5f, pitch * 0.1f), cell = pitch - 2 * inset, radius = cell * 0.2f;
        for (int k = 0; k < sideCount; ++k) {
            const Side& side = sides[k];
            const int rows = std::max(1, static_cast<int>(side.extent / pitch));
            for (int c = 0; c < columns; ++c) {
                const float level = std::max(a.level[2 * c], a.level[2 * c + 1]), crest = std::max(a.peak[2 * c], a.peak[2 * c + 1]);
                const int lit = static_cast<int>(std::lround(level * rows)), cap = static_cast<int>(std::lround(crest * rows)) - 1;
                const Tint tone = colors.tint(c / (columns - 1.0f));
                const float x = left + c * pitch + inset;
                for (int r = 0; r < rows; ++r) {
                    const float height = static_cast<float>(r + 1) / rows;
                    if (r < lit) solid->SetColor(Hsv(tone.h, tone.s * (1.0f - 0.3f * height), tone.v * (0.55f + 0.45f * height)));
                    else if (r == cap) solid->SetColor(colors.highlight(0.9f));
                    else if (s.detail.glow) solid->SetColor(ColorOf(tone, 0.07f));
                    else continue;
                    const D2D1_RECT_F square = Span(x, x + cell, side.base + side.dir * (r * pitch + inset), side.dir, cell);
                    t->FillRoundedRectangle(D2D1::RoundedRect(square, radius, radius), solid);
                }
            }
        }
        break;
    }
    case VisualizerStyle::EqLine:
        DrawEqLine(surface, a, colors, left, right, sides[0], sides[0].extent * 0.94f, where, scale, 1.0f);
        break;
    case VisualizerStyle::Waterfall: {
        const float pitch = areaW / kBands, inset = pitch >= 6 * scale ? pitch * 0.08f : 0.0f;
        const float phase = a.phase();
        for (int k = 0; k < sideCount; ++k) {
            const Side& side = sides[k];
            const int rows = std::min({kHistory, s.detail.rows, static_cast<int>(side.extent / pitch)});
            for (int r = -1; r < rows; ++r) { // r = -1: the current spectrum, entering from the base
                const auto& row = r < 0 ? a.level : a.past(r);
                const float inner = std::max(0.0f, (r + phase) * pitch + inset);
                const float outer = std::min(side.extent, (r + 1 + phase) * pitch - inset);
                if (outer <= inner) continue;
                const float fade = 1.0f - 0.6f * std::max(0, r) / std::max(1, rows);
                for (int b = 0; b < kBands; ++b) {
                    const float v = row[b];
                    if (v < 0.05f) continue;
                    Tint tone = colors.tint(v);
                    if (v > 0.85f) tone = Mix(tone, colors.accent, (v - 0.85f) / 0.15f);
                    solid->SetColor(Hsv(tone.h, tone.s, tone.v * (0.35f + 0.65f * std::sqrt(v)), fade));
                    const float x = left + b * pitch;
                    t->FillRectangle(Span(x + inset, x + pitch - inset, side.base + side.dir * inner, side.dir, outer - inner), solid);
                }
            }
        }
        break;
    }
    case VisualizerStyle::Waves: {
        const std::array<float, kBands>* layers[] = {&a.past(8), &a.past(4), &a.level};
        const float extent = sides[0].extent * 0.9f;
        for (int k = 0; k < 3; ++k) {
            const auto& source = *layers[k];
            std::array<float, kBands> wave{};
            for (int b = 0; b < kBands; ++b)
                wave[b] = 0.25f * source[std::max(0, b - 1)] + 0.5f * source[b] + 0.25f * source[std::min(kBands - 1, b + 1)];
            const D2D1_COLOR_F color = ColorOf(colors.ramp[k]);
            if (const auto area = SpectrumPath(wave.data(), kBands, left, right, sides[0].base, extent, where, true)) {
                solid->SetColor(D2D1::ColorF(color.r, color.g, color.b, 0.16f + 0.1f * k));
                t->FillGeometry(area.Get(), solid);
            }
            if (const auto line = SpectrumPath(wave.data(), kBands, left, right, sides[0].base, extent, where, false)) {
                solid->SetColor(k == 2 ? ColorOf(Mix(colors.ramp[k], colors.accent, 0.35f), 0.95f)
                                       : D2D1::ColorF(color.r, color.g, color.b, 0.55f + 0.2f * k));
                t->DrawGeometry(line.Get(), solid, (1.5f + 0.6f * k) * scale, s.round.Get());
            }
        }
        break;
    }
    case VisualizerStyle::Bubbles:
        DrawBubbles(surface, s.scene, a, colors, stage);
        break;
    case VisualizerStyle::Laser:
        DrawLaser(surface, a, colors, stage, time);
        break;
    case VisualizerStyle::Lightning:
        DrawLightning(surface, s.scene, a, colors, stage);
        break;
    case VisualizerStyle::Notes:
        DrawNotes(surface, s.scene, a, colors, stage, time);
        break;
    case VisualizerStyle::Fountains:
        DrawFountains(surface, s.scene, a, colors, stage);
        break;
    case VisualizerStyle::Diamond:
        DrawDiamond(surface, a, colors, stage, time);
        break;
    case VisualizerStyle::DiscoBall:
        DrawDiscoBall(surface, a, colors, stage, time);
        break;
    case VisualizerStyle::Kaleidoscope:
        DrawKaleidoscope(surface, a, colors, stage, time);
        break;
    case VisualizerStyle::Starfield:
        DrawStarfield(surface, s.scene, a, colors, stage);
        break;
    case VisualizerStyle::Fireworks:
        DrawFireworks(surface, s.scene, a, colors, stage);
        break;
    case VisualizerStyle::LavaLamp:
        DrawLavaLamp(surface, a, colors, stage, time);
        break;
    case VisualizerStyle::PlasmaBall:
        DrawPlasmaBall(surface, a, colors, stage, time);
        break;
    case VisualizerStyle::Speaker:
        DrawSpeaker(surface, a, colors, stage, time);
        break;
    case VisualizerStyle::Tunnel:
        DrawTunnel(surface, a, colors, stage, time);
        break;
    case VisualizerStyle::VuMeters:
        DrawVuMeters(surface, a, colors, stage);
        break;
    case VisualizerStyle::Vinyl:
        DrawVinyl(surface, a, colors, stage, time);
        break;
    case VisualizerStyle::Aurora:
        DrawAurora(surface, a, colors, stage, time);
        break;
    case VisualizerStyle::Circle:
    default: {
        const D2D1_POINT_2F c{(left + right) / 2, mid};
        const float extent = std::min(areaW, areaH);
        const float core = extent * 0.2f * (1.0f + 0.25f * a.bass);
        auto* glow = surface.lights[0].Get();
        glow->SetCenter(c);
        glow->SetRadiusX(core * 1.4f);
        glow->SetRadiusY(core * 1.4f);
        glow->SetOpacity(0.35f + 0.5f * a.bass);
        t->FillEllipse(D2D1::Ellipse(c, core * 1.4f, core * 1.4f), glow);
        constexpr int spokes = kBands * 2;
        const float stroke = std::max(1.5f * scale, 2 * kPi * core / spokes * 0.55f);
        for (int k = 0; k < spokes; ++k) {
            const int band = k < kBands ? k : spokes - 1 - k;
            const float angle = -kPi / 2 + k * 2 * kPi / spokes;
            const float length = 2 * scale + a.level[band] * extent * 0.3f;
            const D2D1_POINT_2F from{c.x + std::cos(angle) * core, c.y + std::sin(angle) * core};
            const D2D1_POINT_2F to{c.x + std::cos(angle) * (core + length), c.y + std::sin(angle) * (core + length)};
            solid->SetColor(colors.at(band / (kBands - 1.0f)));
            t->DrawLine(from, to, solid, stroke);
        }
        solid->SetColor(colors.highlight(0.85f));
        t->DrawEllipse(D2D1::Ellipse(c, core, core), solid, std::max(1.0f, 1.5f * scale));
        break;
    }
    }

    const D2D1_COLOR_F text = D2D1::ColorF(1.0f, 0.97f, 1.0f, 0.95f);
    std::wstring styleName = VisualizerStyleLabel(style);
    if (anchored) (styleName += L" · ") += VisualizerPlacementLabel(where);
    if (view.full) {
        Label(t, s.title.Get(), solid, L"Maximus Audio — " + styleName, D2D1::RectF(margin, 24 * scale, w - margin, 70 * scale), scale, text);
        const float age = (GetTickCount64() - view.opened) / 1000.0f;
        if (age < 4.0f) {
            Label(t, s.caption.Get(), solid, Tr(L"Press any key or click to return."),
                     D2D1::RectF(margin, h - 44 * scale, w - margin, h - 16 * scale), scale,
                     D2D1::ColorF(1, 1, 1, std::min(1.0f, 4.0f - age) * 0.8f), DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    } else if (view.floating) {
        const float age = (GetTickCount64() - view.opened) / 1000.0f;
        if (age < kHintSeconds) {
            Label(t, s.caption.Get(), solid, Tr(L"Drag to move, double-click or Esc to close."),
                  D2D1::RectF(10 * scale, 6 * scale, w - 10 * scale, 24 * scale), scale,
                  D2D1::ColorF(1, 1, 1, std::min(1.0f, kHintSeconds - age) * 0.8f), DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    } else if (captioned) {
        solid->SetColor(D2D1::ColorF(0, 0, 0, 0.4f));
        t->FillRectangle(D2D1::RectF(0, 0, w, 28 * scale), solid);
        Label(t, s.caption.Get(), solid, view.caption, D2D1::RectF(10 * scale, 5 * scale, w - 10 * scale, 25 * scale), scale, text);
    } else if (!view.panel) {
        Label(t, s.caption.Get(), solid, view.caption, D2D1::RectF(10 * scale, 6 * scale, w - 10 * scale, 24 * scale), scale, text);
    }
    // A picture stand-in is never labelled "demo" or "waiting": it just moves.
    if (!view.stand && view.panel && s.demo) {
        Label(t, s.caption.Get(), solid, Tr(L"Demo: no sound playing"), D2D1::RectF(10 * scale, 4 * scale, w - 10 * scale, 22 * scale),
              scale, D2D1::ColorF(1, 1, 1, 0.7f), DWRITE_TEXT_ALIGNMENT_TRAILING);
    } else if (!view.stand && (s.capture.failed() || (!s.live && a.energy < 0.01f))) {
        Label(t, s.caption.Get(), solid, s.capture.failed() ? Tr(L"Sound capture unavailable") : Tr(L"Waiting for sound…"),
                 D2D1::RectF(0, (top + bottom) / 2 - 10 * scale, w, (top + bottom) / 2 + 10 * scale), scale,
                 D2D1::ColorF(1, 1, 1, 0.6f), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    DrawLyrics(view, t, solid, w, h, view.full ? 64.0f * scale : 0.0f, time);
    const HRESULT drawn = t->EndDraw();
    if (SUCCEEDED(drawn)) {
        view.failures = 0;
        if (!surface.software) s.presented = true;
    } else if (drawn == D2DERR_RECREATE_TARGET) {
        surface.Reset(); // graphics device reset: recreated on the next render
    } else {
        ++view.failures;
        if (!s.presented && !s.software && view.failures >= kPresentRetries) {
            s.software = true; // the adapter cannot present (remote or virtual display): rasterize on the CPU instead
            view.failures = 0;
        } else if (view.failures % kPresentRetries == 0) {
            surface.Reset();
        }
        if (view.failures >= kPresentGiveUp) view.retryAt = GetTickCount64() + kPresentBackoffMs;
    }
}

View* ViewOf(HWND hwnd) { return reinterpret_cast<View*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)); }

// USER timers fire on a 15.6 ms grid: the closest period at or above `ms` that lands on it (a 31 ms timer gives 32 frames
// per second, a 33 ms one only 21).
UINT TimerPeriod(double ms) {
    constexpr double grid = 15.625;
    const int ticks = std::max(1, static_cast<int>(std::ceil(ms / grid - 0.05)));
    return ticks == 1 ? 15u : static_cast<UINT>(ticks * grid - 0.5);
}

void Arm(UINT ms) {
    auto& s = State();
    if (s.clock && ms != s.clockMs && SetTimer(s.clock, kFrameTimer, ms, nullptr)) s.clockMs = ms;
}

void Disarm() {
    auto& s = State();
    if (s.clock && s.clockMs) KillTimer(s.clock, kFrameTimer);
    s.clockMs = 0;
}

void StopIfUnused() {
    auto& s = State();
    if (s.preview.hwnd || s.full.hwnd || s.floating.hwnd || s.meters || s.panels) return;
    s.capture.Stop();
    s.analyzer.Clear();
    s.scene.Reset(VisualizerStyle::Count);
    s.last = {};
    if (s.panelViews.empty()) Disarm();
}

// Visible, not minimized and not on another virtual desktop.
bool Shown(HWND hwnd) {
    if (!IsWindowVisible(hwnd)) return false;
    const HWND root = GetAncestor(hwnd, GA_ROOT);
    if (!root) return true;
    BOOL cloaked = FALSE;
    return !IsIconic(root) && !(SUCCEEDED(DwmGetWindowAttribute(root, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked);
}

LRESULT CALLBACK ClockProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

HWND ClockWindow() {
    auto& s = State();
    if (s.clock) return s.clock;
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    if (!GetClassInfoExW(instance, kClockClass, &wc)) {
        wc = WNDCLASSEXW{sizeof(wc)};
        wc.lpfnWndProc = ClockProc;
        wc.hInstance = instance;
        wc.lpszClassName = kClockClass;
        if (!RegisterClassExW(&wc)) return nullptr;
    }
    s.clock = CreateWindowExW(0, kClockClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
    return s.clock;
}

// Cadence wanted at full quality: full screen asks for 60 frames per second, every other view for 30.
double BaseMs() { return State().full.hwnd ? kFullFrameMs : kPreviewFrameMs; }

// Starts the frame clock when it is stopped or only watching; a running clock is left alone.
void Wake() {
    auto& s = State();
    if (!ClockWindow() || (s.clockMs && s.clockMs != kWatchMs)) return;
    s.governor.SetBase(BaseMs());
    s.governor.Restart();
    Arm(TimerPeriod(s.governor.base()));
}

// Studio panel: subscribes to the capture only while shown.
void Track(View& view) {
    auto& s = State();
    const bool active = Shown(view.hwnd);
    if (active == view.active) return;
    view.active = active;
    if (active) {
        ++s.panels;
        s.capture.Start();
        Wake();
    } else {
        --s.panels;
        StopIfUnused();
    }
}

// The one frame timer of every view. It is the lowest-priority message of the thread, so input is never held up by a
// frame: a heavy scene lowers its own quality (the governor) rather than the responsiveness of the studio.
void Tick() {
    auto& s = State();
    ++s.ticks;
    if (s.rendered) {
        s.governor.Record(s.spentMs);
        s.detail = VisualDetailOf(s.governor.level());
    }
    s.spentMs = 0.0;
    s.rendered = 0;
    int shown = 0;
    bool away = false;
    for (View* view : s.panelViews) {
        Track(*view);
        shown += view->active;
        away = away || (!view->active && IsWindowVisible(view->hwnd));
    }
    const bool full = s.full.hwnd != nullptr;
    if (!full && !s.preview.hwnd && !s.floating.hwnd && !shown) {
        // A hidden panel (studio in the tray, another page) wakes the clock when it paints again; a minimized one or one
        // on another desktop paints nothing when it comes back, so it is watched.
        if (away) Arm(kWatchMs);
        else Disarm();
        return;
    }
    if (full) {
        InvalidateRect(s.full.hwnd, nullptr, FALSE); // it covers the other views, which stay still
    } else {
        for (const View* view : {&s.preview, &s.floating}) if (view->hwnd) InvalidateRect(view->hwnd, nullptr, FALSE);
        for (const View* view : s.panelViews) if (view->active) InvalidateRect(view->hwnd, nullptr, FALSE);
    }
    s.governor.SetBase(BaseMs());
    Arm(TimerPeriod(std::max(s.governor.base(), s.governor.intervalMs())));
}

LRESULT CALLBACK ClockProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_TIMER && wParam == kFrameTimer) {
        Tick();
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void Destroy(View& view) {
    if (view.hwnd) DestroyWindow(view.hwnd); // WM_DESTROY releases the surface and stops the capture when nothing else is shown
}

// Saved position and size; ignored when no monitor shows them anymore.
bool SavedOverlayRect(RECT& rect) {
    DWORD size = sizeof(rect);
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, kOverlayRectValue, RRF_RT_REG_BINARY, nullptr, &rect, &size) != ERROR_SUCCESS ||
        size != sizeof(rect) || rect.right - rect.left < kOverlayMinWidth || rect.bottom - rect.top < kOverlayMinHeight) return false;
    return MonitorFromRect(&rect, MONITOR_DEFAULTTONULL) != nullptr;
}

void SaveOverlayRect(HWND hwnd) {
    RECT rect{};
    if (!IsIconic(hwnd) && GetWindowRect(hwnd, &rect))
        RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, kOverlayRectValue, REG_BINARY, &rect, sizeof(rect));
}

RECT DefaultOverlayRect() {
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &monitor);
    const UINT dpi = GetDpiForSystem();
    const int width = MulDiv(kOverlayWidth, dpi, 96), height = MulDiv(kOverlayHeight, dpi, 96), gap = MulDiv(24, dpi, 96);
    const RECT& work = monitor.rcWork;
    return RECT{work.right - gap - width, work.bottom - gap - height, work.right - gap, work.bottom - gap};
}

LRESULT OverlayHitTest(HWND hwnd, LPARAM lParam) {
    const POINT p{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    RECT r{};
    GetWindowRect(hwnd, &r);
    const int edge = MulDiv(kOverlayEdge, GetDpiForWindow(hwnd), 96);
    const bool left = p.x < r.left + edge, right = p.x >= r.right - edge, top = p.y < r.top + edge, bottom = p.y >= r.bottom - edge;
    if (top) return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
    if (bottom) return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
    if (left) return HTLEFT;
    if (right) return HTRIGHT;
    return HTCAPTION;
}

void OverlayMenu(HWND hwnd, LPARAM lParam) {
    POINT at{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    if (at.x == -1 && at.y == -1) { // keyboard (Shift+F10): top-left corner
        RECT r{};
        GetWindowRect(hwnd, &r);
        at = {r.left + 16, r.top + 16};
    }
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    enum : UINT { kFullScreen = 1, kClose = 2 };
    AppendMenuW(menu, MF_STRING, kFullScreen, Tr(L"Full screen"));
    AppendMenuW(menu, MF_STRING, kClose, Tr(L"Close"));
    SetForegroundWindow(hwnd);
    const UINT chosen = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, at.x, at.y, 0, hwnd, nullptr));
    DestroyMenu(menu);
    if (chosen == kFullScreen) ShowVisualizerFullScreen(reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE)));
    else if (chosen == kClose) PostMessageW(hwnd, WM_CLOSE, 0, 0);
}

// Messages specific to the floating view; true when handled (`result` is set).
bool OverlayMessage(View& view, HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam, LRESULT& result) {
    result = 0;
    switch (message) {
    case WM_NCCALCSIZE:
        if (!wParam) return false;
        return true; // no visible frame: the client area is the whole window
    case WM_NCHITTEST:
        result = OverlayHitTest(hwnd, lParam);
        return true;
    case WM_NCLBUTTONDBLCLK:
        if (wParam != HTCAPTION) return false;
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return true;
    case WM_CONTEXTMENU:
        OverlayMenu(hwnd, lParam);
        return true;
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return true;
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
        const UINT dpi = GetDpiForWindow(hwnd);
        info->ptMinTrackSize = {MulDiv(kOverlayMinWidth, dpi, 96), MulDiv(kOverlayMinHeight, dpi, 96)};
        return true;
    }
    case WM_DPICHANGED: {
        const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                     suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return true;
    }
    case WM_DISPLAYCHANGE: {
        RECT r{};
        GetWindowRect(hwnd, &r);
        if (!MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) {
            r = DefaultOverlayRect();
            SetWindowPos(hwnd, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE);
        }
        return true;
    }
    case WM_EXITSIZEMOVE:
        SaveOverlayRect(hwnd);
        return true;
    case WM_DESTROY:
        SaveOverlayRect(hwnd);
        if (view.notify && IsWindow(view.notify)) PostMessageW(view.notify, WM_APP_REFRESH, 0, 0);
        view.notify = nullptr;
        return false;
    default:
        return false;
    }
}

LRESULT CALLBACK VisualizerProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* view = static_cast<View*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(view));
        view->hwnd = hwnd;
    }
    View* view = ViewOf(hwnd);
    if (!view) return DefWindowProcW(hwnd, message, wParam, lParam);
    if (view->floating) {
        LRESULT result = 0;
        if (OverlayMessage(*view, hwnd, message, wParam, lParam, result)) return result;
        switch (message) { // mouse and keyboard do not close the floating view
        case WM_SYSKEYDOWN:
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_XBUTTONDOWN:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
        case WM_ACTIVATE:
        case WM_MOUSEACTIVATE:
            return DefWindowProcW(hwnd, message, wParam, lParam);
        default:
            break;
        }
    }
    const auto leave = [&] {
        if (view->full) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        else HideVisualizerPreview();
    };
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        Render(*view);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SIZE:
        if (view->surface.target) view->surface.target->Resize(D2D1::SizeU(LOWORD(lParam), HIWORD(lParam)));
        return 0;
    case WM_DISPLAYCHANGE:
        if (view->full) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return 0;
    case WM_MOUSEACTIVATE:
        return view->full ? MA_ACTIVATE : MA_NOACTIVATE;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_XBUTTONDOWN:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        leave();
        return 0;
    case WM_ACTIVATE:
        if (view->full && LOWORD(wParam) == WA_INACTIVE) leave();
        break; // DefWindowProc gives the keyboard focus to the activated window
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: {
        view->surface.Reset();
        view->hwnd = nullptr;
        StopIfUnused();
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// A caption is drawn on one line: its line breaks become separators.
std::wstring OneLine(const wchar_t* text) {
    const std::wstring_view source = text && !IS_INTRESOURCE(text) ? text : L"";
    std::wstring line;
    bool broken = false;
    for (const wchar_t c : source) {
        if (c == L'\r' || c == L'\n') {
            broken = !line.empty();
            continue;
        }
        if (broken) line += L" \u00B7 ";
        broken = false;
        line += c;
    }
    return line;
}

LRESULT CALLBACK PanelProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* created = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* view = new (std::nothrow) View{.panel = true};
        if (!view) return FALSE;
        view->hwnd = hwnd;
        view->stand = (created->style & kVisualizerCaption) != 0;
        if (view->stand) view->caption = OneLine(created->lpszName);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(view));
        State().panelViews.push_back(view);
    }
    View* view = ViewOf(hwnd);
    if (!view) return DefWindowProcW(hwnd, message, wParam, lParam);
    switch (message) {
    case WM_CREATE:
        Wake();
        return 0;
    case WM_SHOWWINDOW:
        if (wParam) Wake();
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        Track(*view);
        if (view->active) Render(*view);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SIZE:
        if (view->surface.target) view->surface.target->Resize(D2D1::SizeU(LOWORD(lParam), HIWORD(lParam)));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_SETTEXT:
        if (view->stand) {
            view->caption = OneLine(reinterpret_cast<const wchar_t*>(lParam));
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break;
    case WM_LBUTTONDBLCLK:
        if (view->stand) { // the video panel decides (full screen, separate window)
            if (const HWND parent = GetParent(hwnd)) SendMessageW(parent, WM_LBUTTONDBLCLK, wParam, lParam);
        } else {
            ShowVisualizerFullScreen(reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE)));
        }
        return 0;
    case WM_DESTROY: {
        auto& s = State();
        s.panelViews.erase(std::remove(s.panelViews.begin(), s.panelViews.end(), view), s.panelViews.end());
        if (view->active) {
            view->active = false;
            --s.panels;
        }
        view->surface.Reset();
        StopIfUnused();
        return 0;
    }
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete view;
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool RegisterClasses(HINSTANCE instance) {
    for (const wchar_t* name : {kPreviewClass, kFullClass, kOverlayClass}) {
        WNDCLASSEXW wc{sizeof(wc)};
        if (GetClassInfoExW(instance, name, &wc)) continue;
        wc = WNDCLASSEXW{sizeof(wc)};
        wc.style = name == kPreviewClass ? CS_DROPSHADOW : 0u;
        wc.lpfnWndProc = VisualizerProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_MAXIMUS_AUDIO));
        wc.lpszClassName = name;
        if (!RegisterClassExW(&wc)) return false;
    }
    return true;
}

} // namespace

const wchar_t* VisualizerStyleLabel(VisualizerStyle style) {
    switch (style) {
    case VisualizerStyle::Spectrum: return Tr(L"Classic spectrum");
    case VisualizerStyle::Disco: return Tr(L"Disco");
    case VisualizerStyle::Oscilloscope: return Tr(L"Oscilloscope");
    case VisualizerStyle::Mirror: return Tr(L"Mirror");
    case VisualizerStyle::Circle: return Tr(L"Circle");
    case VisualizerStyle::Squares: return Tr(L"Square bars");
    case VisualizerStyle::EqLine: return Tr(L"Equalizer line");
    case VisualizerStyle::Waterfall: return Tr(L"Waterfall");
    case VisualizerStyle::Waves: return Tr(L"Waves");
    case VisualizerStyle::Bubbles: return Tr(L"Bubbles");
    case VisualizerStyle::Laser: return Tr(L"Laser");
    case VisualizerStyle::Lightning: return Tr(L"Lightning");
    case VisualizerStyle::Notes: return Tr(L"Music notes");
    case VisualizerStyle::Fountains: return Tr(L"Fountains");
    case VisualizerStyle::Diamond: return Tr(L"Diamond");
    case VisualizerStyle::DiscoBall: return Tr(L"Disco ball");
    case VisualizerStyle::Kaleidoscope: return Tr(L"Kaleidoscope");
    case VisualizerStyle::Starfield: return Tr(L"Starfield");
    case VisualizerStyle::Fireworks: return Tr(L"Fireworks");
    case VisualizerStyle::LavaLamp: return Tr(L"Lava lamp");
    case VisualizerStyle::PlasmaBall: return Tr(L"Plasma ball");
    case VisualizerStyle::Speaker: return Tr(L"Speaker");
    case VisualizerStyle::Tunnel: return Tr(L"Tunnel");
    case VisualizerStyle::VuMeters: return Tr(L"VU meters");
    case VisualizerStyle::Vinyl: return Tr(L"Vinyl");
    case VisualizerStyle::Aurora: return Tr(L"Aurora");
    default: return L"";
    }
}

const wchar_t* VisualizerStyleHint(VisualizerStyle style) {
    switch (style) {
    case VisualizerStyle::Spectrum: return Tr(L"Winamp-style LED bars: the gradient runs from base to top, the accent colors the peaks.");
    case VisualizerStyle::Disco: return Tr(L"Rounded bars with square bases on a dance floor: gradient from bass to treble, peak balls in the accent color.");
    case VisualizerStyle::Oscilloscope: return Tr(L"Smoothed waveform and equalizer line: gradient from left to right, accent on the peaks and baseline.");
    case VisualizerStyle::Mirror: return Tr(L"Bars mirrored around the center: gradient from bass to treble, peaks in the accent color.");
    case VisualizerStyle::Circle: return Tr(L"Spokes around a core that pulses with the bass: gradient around the circle, ring in the accent color.");
    case VisualizerStyle::Squares: return Tr(L"Columns of lit squares: one gradient color per column, peak square in the accent color.");
    case VisualizerStyle::EqLine: return Tr(L"Smoothed spectrum curve: gradient from bass to treble, dotted peaks and baseline in the accent color.");
    case VisualizerStyle::Waterfall: return Tr(L"Scrolling spectrogram: the gradient runs from low to high levels, spikes turn to the accent color.");
    case VisualizerStyle::Waves: return Tr(L"Three spectrum waves, from past to present: one gradient color per wave, the accent lights the front wave.");
    case VisualizerStyle::Bubbles: return Tr(L"Bubbles rise with each band and pop at the surface: gradient from bass to treble, highlights in the accent color.");
    case VisualizerStyle::Laser: return Tr(L"Three spotlights sweep the stage, one beam per band group: gradient from bass to treble, beam cores in the accent color.");
    case VisualizerStyle::Lightning: return Tr(L"Lightning strikes on every bass hit and the treble throws sparks: glow in the gradient, core in the accent color.");
    case VisualizerStyle::Notes: return Tr(L"Notes fly up from active bands above a rippling staff: gradient from bass to treble, staff in the accent color.");
    case VisualizerStyle::Fountains: return Tr(L"Sixteen water jets follow the spectrum from bass to treble: jets in the gradient, highlights at the top in the accent color.");
    case VisualizerStyle::Diamond: return Tr(L"A faceted gem: each facet lights up with its band, gradient from bass to treble, glints and rays in the accent color.");
    case VisualizerStyle::DiscoBall: return Tr(L"A mirror ball throws light spots across the stage: gradient from bass to treble, glints in the accent color.");
    case VisualizerStyle::Kaleidoscope: return Tr(L"Three rings of petals turn against each other and swell with the music: one gradient color per ring, outlines in the accent color.");
    case VisualizerStyle::Starfield: return Tr(L"Stars rush past you, faster on the bass: gradient from bass to treble, the brightest stars in the accent color.");
    case VisualizerStyle::Fireworks: return Tr(L"Rockets climb on every bass hit and burst into sparks: gradient for the bursts, flashes in the accent color.");
    case VisualizerStyle::LavaLamp: return Tr(L"Glowing blobs drift and swell with the spectrum: gradient from bass to treble, hot cores in the accent color.");
    case VisualizerStyle::PlasmaBall: return Tr(L"A plasma globe: filaments crawl from the electrode to the glass and glow with each band: gradient from bass to treble, core in the accent color.");
    case VisualizerStyle::Speaker: return Tr(L"Two loudspeakers: woofers pump and ring with the bass, tweeters shimmer with the treble: gradient from bass to treble, rims in the accent color.");
    case VisualizerStyle::Tunnel: return Tr(L"Rings rush toward you down a tunnel and thicken with the spectrum: gradient from far to near, every fifth ring in the accent color.");
    case VisualizerStyle::VuMeters: return Tr(L"Three analog needle meters for bass, mid and treble: gradient on the red zone and lamps, the face takes the accent color.");
    case VisualizerStyle::Vinyl: return Tr(L"A record spins on its deck and its grooves ripple with the spectrum: gradient across the grooves, tonearm and glints in the accent color.");
    case VisualizerStyle::Aurora: return Tr(L"Northern lights ripple over a night sky, one curtain per band group: gradient from bass to treble, stars in the accent color.");
    default: return L"";
    }
}

bool VisualizerStyleUsesPlacement(VisualizerStyle style) {
    return style < VisualizerStyle::Bubbles && style != VisualizerStyle::Mirror && style != VisualizerStyle::Circle;
}

const wchar_t* VisualizerPlacementLabel(VisualizerPlacement placement) {
    switch (placement) {
    case VisualizerPlacement::Bottom: return Tr(L"Bottom");
    case VisualizerPlacement::Center: return Tr(L"Middle");
    case VisualizerPlacement::Top: return Tr(L"Top");
    default: return L"";
    }
}

namespace {

// DWORD setting read once from the registry, then cached; an out-of-range value gives `fallback`.
template <typename Enum>
Enum LoadSetting(std::optional<Enum>& cache, const wchar_t* name, Enum fallback) {
    if (!cache) {
        DWORD value = 0, size = sizeof(value);
        const bool valid = RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS &&
                           value < static_cast<DWORD>(Enum::Count);
        cache = valid ? static_cast<Enum>(value) : fallback;
    }
    return *cache;
}

template <typename Enum>
void StoreSetting(std::optional<Enum>& cache, const wchar_t* name, Enum value) {
    if (value >= Enum::Count) return;
    cache = value;
    const DWORD data = static_cast<DWORD>(value);
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, name, REG_DWORD, &data, sizeof(data));
    Redraw();
}

} // namespace

VisualizerStyle CurrentVisualizerStyle() { return LoadSetting(State().style, kStyleValue, VisualizerStyle::Disco); }
void SetVisualizerStyle(VisualizerStyle style) { StoreSetting(State().style, kStyleValue, style); }
VisualizerPlacement CurrentVisualizerPlacement() { return LoadSetting(State().placement, kPlacementValue, VisualizerPlacement::Bottom); }
void SetVisualizerPlacement(VisualizerPlacement placement) { StoreSetting(State().placement, kPlacementValue, placement); }

VisualizerPalette DefaultVisualizerPalette(VisualizerStyle style) {
    constexpr COLORREF white = RGB(255, 255, 255), night = RGB(51, 15, 87);
    const auto palette = [](COLORREF low, COLORREF middle, COLORREF high, COLORREF accent, COLORREF back, bool animated) {
        return VisualizerPalette{{low, middle, high, accent, back}, animated};
    };
    switch (style) {
    case VisualizerStyle::Spectrum: return palette(RGB(26, 235, 107), RGB(255, 219, 31), RGB(255, 56, 77), white, night, false);
    case VisualizerStyle::Disco: return palette(RGB(255, 71, 71), RGB(71, 255, 163), RGB(255, 71, 255), white, night, true);
    case VisualizerStyle::Oscilloscope:
    case VisualizerStyle::EqLine: return palette(RGB(255, 64, 191), RGB(158, 82, 255), RGB(51, 217, 255), white, night, false);
    case VisualizerStyle::Mirror: return palette(RGB(255, 77, 196), RGB(106, 77, 255), RGB(77, 255, 255), white, night, false);
    case VisualizerStyle::Circle: return palette(RGB(255, 77, 77), RGB(77, 255, 136), RGB(196, 77, 255), white, night, true);
    case VisualizerStyle::Squares: return palette(RGB(255, 51, 221), RGB(51, 51, 255), RGB(51, 255, 221), white, night, false);
    case VisualizerStyle::Waterfall: return palette(RGB(121, 26, 255), RGB(255, 51, 119), RGB(255, 244, 128), white, night, false);
    case VisualizerStyle::Waves: return palette(RGB(77, 225, 255), RGB(106, 77, 255), RGB(255, 77, 225), white, night, false);
    case VisualizerStyle::Bubbles: return palette(RGB(64, 224, 255), RGB(110, 140, 255), RGB(220, 110, 255), white, RGB(10, 24, 60), false);
    case VisualizerStyle::Laser: return palette(RGB(255, 40, 90), RGB(60, 255, 120), RGB(60, 160, 255), white, RGB(12, 4, 24), true);
    case VisualizerStyle::Lightning:
        return palette(RGB(130, 90, 255), RGB(90, 200, 255), RGB(255, 110, 220), RGB(245, 245, 255), RGB(14, 10, 40), false);
    case VisualizerStyle::Notes: return palette(RGB(255, 200, 60), RGB(255, 90, 170), RGB(120, 220, 255), white, night, false);
    case VisualizerStyle::Fountains: return palette(RGB(40, 160, 255), RGB(60, 230, 230), RGB(200, 255, 255), white, RGB(6, 20, 45), false);
    case VisualizerStyle::Diamond: return palette(RGB(60, 170, 255), RGB(160, 120, 255), RGB(255, 150, 220), white, RGB(6, 10, 32), false);
    case VisualizerStyle::DiscoBall: return palette(RGB(255, 60, 120), RGB(255, 200, 60), RGB(60, 200, 255), white, RGB(14, 6, 30), true);
    case VisualizerStyle::Kaleidoscope: return palette(RGB(255, 80, 160), RGB(120, 90, 255), RGB(60, 230, 200), white, RGB(16, 6, 36), true);
    case VisualizerStyle::Starfield: return palette(RGB(80, 150, 255), RGB(170, 110, 255), RGB(255, 120, 200), white, RGB(2, 4, 16), false);
    case VisualizerStyle::Fireworks: return palette(RGB(255, 90, 60), RGB(255, 210, 80), RGB(90, 200, 255), RGB(255, 250, 230), RGB(4, 6, 24), false);
    case VisualizerStyle::LavaLamp: return palette(RGB(255, 70, 40), RGB(255, 150, 40), RGB(255, 80, 170), RGB(255, 240, 150), RGB(28, 6, 24), false);
    case VisualizerStyle::PlasmaBall: return palette(RGB(130, 60, 255), RGB(255, 70, 200), RGB(70, 200, 255), white, RGB(6, 2, 18), true);
    case VisualizerStyle::Speaker: return palette(RGB(255, 60, 60), RGB(255, 170, 50), RGB(80, 200, 255), white, RGB(14, 10, 18), false);
    case VisualizerStyle::Tunnel: return palette(RGB(255, 50, 120), RGB(150, 70, 255), RGB(50, 220, 255), white, RGB(4, 2, 14), true);
    case VisualizerStyle::VuMeters: return palette(RGB(60, 220, 110), RGB(255, 200, 60), RGB(255, 70, 70), RGB(255, 246, 220), RGB(26, 16, 10), false);
    case VisualizerStyle::Vinyl: return palette(RGB(255, 120, 60), RGB(255, 200, 90), RGB(255, 80, 120), RGB(255, 240, 220), RGB(20, 10, 12), false);
    case VisualizerStyle::Aurora: return palette(RGB(40, 255, 150), RGB(60, 170, 255), RGB(200, 90, 255), RGB(230, 255, 245), RGB(2, 6, 20), false);
    default: return palette(RGB(26, 235, 107), RGB(255, 219, 31), RGB(255, 56, 77), white, night, false);
    }
}

VisualizerPalette CurrentVisualizerPalette(VisualizerStyle style) {
    if (style >= VisualizerStyle::Count) return DefaultVisualizerPalette(style);
    auto& cache = State().palettes[static_cast<size_t>(style)];
    if (!cache) {
        VisualizerPalette palette = DefaultVisualizerPalette(style);
        StoredPalette stored;
        DWORD size = sizeof(stored);
        if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, PaletteName(style).c_str(), RRF_RT_REG_BINARY, nullptr, &stored, &size) ==
                ERROR_SUCCESS && size == sizeof(stored) && stored.version == StoredPalette{}.version) {
            for (size_t i = 0; i < palette.colors.size(); ++i) palette.colors[i] = stored.colors[i] & 0xFFFFFFu;
            palette.animated = stored.animated != 0;
        }
        cache = palette;
    }
    return *cache;
}

void SetVisualizerPalette(VisualizerStyle style, const VisualizerPalette& palette) {
    if (style >= VisualizerStyle::Count) return;
    auto& s = State();
    StoredPalette stored;
    VisualizerPalette clean = palette;
    for (size_t i = 0; i < clean.colors.size(); ++i) stored.colors[i] = clean.colors[i] &= 0xFFFFFFu;
    stored.animated = clean.animated ? 1u : 0u;
    s.palettes[static_cast<size_t>(style)] = clean;
    ++s.paletteVersion;
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, PaletteName(style).c_str(), REG_BINARY, &stored, sizeof(stored));
    Redraw();
}

void ResetVisualizerPalette(VisualizerStyle style) {
    if (style >= VisualizerStyle::Count) return;
    auto& s = State();
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kSettingsKey, PaletteName(style).c_str());
    s.palettes[static_cast<size_t>(style)] = DefaultVisualizerPalette(style);
    ++s.paletteVersion;
    Redraw();
}

const std::vector<VisualizerTheme>& VisualizerThemes() {
    static const std::vector<VisualizerTheme> themes = [] {
        const auto theme = [](const wchar_t* name, COLORREF low, COLORREF middle, COLORREF high, COLORREF accent, COLORREF back,
                              bool animated) {
            return VisualizerTheme{name, VisualizerPalette{{low, middle, high, accent, back}, animated}};
        };
        constexpr COLORREF white = RGB(255, 255, 255);
        return std::vector<VisualizerTheme>{
            theme(TrNoop(L"Neon"), RGB(0, 255, 200), RGB(0, 150, 255), RGB(255, 40, 220), white, RGB(6, 2, 24), false),
            theme(TrNoop(L"Sunset"), RGB(255, 94, 58), RGB(255, 160, 40), RGB(255, 60, 130), RGB(255, 236, 180), RGB(26, 6, 22), false),
            theme(TrNoop(L"Ocean"), RGB(0, 110, 255), RGB(0, 200, 225), RGB(130, 255, 230), RGB(235, 255, 255), RGB(0, 10, 30), false),
            theme(TrNoop(L"Forest"), RGB(20, 140, 70), RGB(120, 205, 50), RGB(235, 245, 100), RGB(250, 255, 215), RGB(4, 16, 8), false),
            theme(TrNoop(L"Ice"), RGB(80, 150, 255), RGB(150, 215, 255), RGB(225, 245, 255), white, RGB(4, 10, 26), false),
            theme(TrNoop(L"Fire"), RGB(200, 20, 0), RGB(255, 120, 0), RGB(255, 225, 60), RGB(255, 255, 200), RGB(16, 2, 0), false),
            theme(TrNoop(L"Candy"), RGB(255, 105, 180), RGB(175, 135, 255), RGB(110, 230, 255), RGB(255, 255, 160), RGB(26, 8, 36), false),
            theme(TrNoop(L"Gold"), RGB(160, 105, 10), RGB(235, 175, 35), RGB(255, 235, 130), RGB(255, 250, 225), RGB(18, 11, 2), false),
            theme(TrNoop(L"Synthwave"), RGB(255, 0, 150), RGB(150, 0, 255), RGB(0, 225, 255), white, RGB(16, 0, 32), false),
            theme(TrNoop(L"Matrix"), RGB(0, 90, 25), RGB(0, 200, 65), RGB(160, 255, 160), RGB(225, 255, 225), RGB(0, 8, 0), false),
            theme(TrNoop(L"Rainbow"), RGB(255, 60, 60), RGB(60, 255, 100), RGB(70, 140, 255), white, RGB(8, 6, 14), true),
            theme(TrNoop(L"Silver"), RGB(105, 105, 105), RGB(175, 175, 175), RGB(235, 235, 235), white, RGB(10, 10, 10), false)};
    }();
    return themes;
}

int MatchVisualizerTheme(const VisualizerPalette& palette) {
    const auto& themes = VisualizerThemes();
    for (size_t i = 0; i < themes.size(); ++i)
        if (themes[i].palette == palette) return static_cast<int>(i);
    return -1;
}

bool RegisterVisualizerPanel(HINSTANCE instance) {
    WNDCLASSEXW wc{sizeof(wc)};
    if (GetClassInfoExW(instance, kVisualizerPanelClass, &wc)) return true;
    wc = WNDCLASSEXW{sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = PanelProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    wc.lpszClassName = kVisualizerPanelClass;
    return RegisterClassExW(&wc) != 0;
}

void SetVisualizerLyricsPreview(HWND panel, bool enabled) {
    wchar_t name[64]{};
    if (!panel || !GetClassNameW(panel, name, static_cast<int>(std::size(name))) || wcscmp(name, kVisualizerPanelClass) != 0) return;
    if (View* view = ViewOf(panel)) {
        view->lyricsPreview = enabled;
        InvalidateRect(panel, nullptr, FALSE);
    }
}

void ShowVisualizerPreview(HINSTANCE instance, const RECT& anchor, const std::wstring& caption) {
    auto& s = State();
    if (s.full.hwnd || !RegisterClasses(instance)) return;
    s.preview.caption = caption;
    if (!s.preview.hwnd) {
        if (!CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kPreviewClass, Tr(L"Maximus Audio — preview"),
                             WS_POPUP, anchor.left, anchor.top, 1, 1, nullptr, nullptr, instance, &s.preview)) return;
        const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
        DwmSetWindowAttribute(s.preview.hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
        const COLORREF border = RGB(150, 82, 200);
        DwmSetWindowAttribute(s.preview.hwnd, DWMWA_BORDER_COLOR, &border, sizeof(border));
    }
    const UINT dpi = GetDpiForWindow(s.preview.hwnd);
    const int width = MulDiv(340, dpi, 96), height = MulDiv(190, dpi, 96), gap = MulDiv(10, dpi, 96);
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT& work = monitor.rcWork;
    int x = (anchor.left + anchor.right) / 2 - width / 2;
    int y = anchor.top - gap - height;
    if (y < work.top) y = anchor.bottom + gap;
    x = std::clamp(x, static_cast<int>(work.left) + gap, std::max(static_cast<int>(work.left) + gap, static_cast<int>(work.right) - width - gap));
    y = std::clamp(y, static_cast<int>(work.top) + gap, std::max(static_cast<int>(work.top) + gap, static_cast<int>(work.bottom) - height - gap));
    SetWindowPos(s.preview.hwnd, HWND_TOPMOST, x, y, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    s.capture.Start();
    Wake();
    InvalidateRect(s.preview.hwnd, nullptr, FALSE);
}

void HideVisualizerPreview() { Destroy(State().preview); }

void ShowVisualizerFullScreen(HINSTANCE instance) {
    auto& s = State();
    HideVisualizerPreview();
    if (s.full.hwnd) {
        SetForegroundWindow(s.full.hwnd);
        return;
    }
    if (!RegisterClasses(instance)) return;
    POINT cursor{};
    GetCursorPos(&cursor);
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &monitor);
    const RECT& r = monitor.rcMonitor;
    if (!CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kFullClass, Tr(L"Maximus Audio — visualizer"), WS_POPUP, r.left, r.top,
                         r.right - r.left, r.bottom - r.top, nullptr, nullptr, instance, &s.full)) return;
    s.full.opened = GetTickCount64();
    ShowWindow(s.full.hwnd, SW_SHOW);
    SetForegroundWindow(s.full.hwnd);
    s.cursor.Enter(s.full.hwnd);
    s.capture.Start();
    Wake();
}

bool ShowVisualizerOverlay(HINSTANCE instance, HWND notify) {
    auto& s = State();
    s.floating.notify = notify;
    if (s.floating.hwnd) {
        ShowWindow(s.floating.hwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(s.floating.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return true;
    }
    if (!RegisterClasses(instance)) return false;
    RECT r{};
    if (!SavedOverlayRect(r)) r = DefaultOverlayRect();
    // Tool window (hidden from the taskbar and Alt+Tab); the resizable frame is invisible (WM_NCCALCSIZE).
    if (!CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kOverlayClass, Tr(L"Maximus Audio — visualizer"), WS_POPUP | WS_THICKFRAME,
                         r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, instance, &s.floating)) return false;
    const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    DwmSetWindowAttribute(s.floating.hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    const COLORREF border = RGB(150, 82, 200);
    DwmSetWindowAttribute(s.floating.hwnd, DWMWA_BORDER_COLOR, &border, sizeof(border));
    SetWindowPos(s.floating.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
    s.floating.opened = GetTickCount64();
    ShowWindow(s.floating.hwnd, SW_SHOWNOACTIVATE);
    s.capture.Start();
    Wake();
    if (notify && IsWindow(notify)) PostMessageW(notify, WM_APP_REFRESH, 0, 0);
    return true;
}

void CloseVisualizerOverlay() { Destroy(State().floating); }

bool VisualizerOverlayVisible() { return State().floating.hwnd != nullptr; }

void AcquireSpectrum() {
    auto& s = State();
    ++s.meters;
    s.capture.Start();
}

void ReleaseSpectrum() {
    auto& s = State();
    if (s.meters > 0) --s.meters;
    StopIfUnused();
}

bool SpectrumBands(int bands, float* levels, const SpectrumCurve* curve) {
    if (!maximus_eq::valid_bands(bands) || !levels) return false;
    auto& s = State();
    if (s.meters && s.bands.Measure(s.capture, bands, levels, curve)) return true;
    std::fill_n(levels, bands, 0.0f);
    if (curve && curve->levels && curve->points > 0) std::fill_n(curve->levels, curve->points, 0.0f);
    return false;
}

void CloseVisualizer() {
    auto& s = State();
    Destroy(s.preview);
    Destroy(s.full);
    Destroy(s.floating);
    s.capture.Stop();
    if (s.clock) DestroyWindow(s.clock);
    s.clock = nullptr;
    s.clockMs = 0;
    s.glyphs = {};
    s.glyphsBuilt = false;
    s.caption.Reset();
    s.title.Reset();
    s.notes.Reset();
    lyricspaint::Release();
    s.ellipsis.Reset();
    s.write.Reset();
    s.round.Reset();
    s.dots.Reset();
    s.d2d.Reset();
}

VisualizerStats VisualizerStatistics() {
    const auto& s = State();
    const int others = (s.preview.hwnd != nullptr) + (s.full.hwnd != nullptr) + (s.floating.hwnd != nullptr);
    VisualizerStats stats;
    stats.views = static_cast<int>(s.panelViews.size()) + others;
    stats.active = s.panels + others;
    stats.clockRunning = s.clockMs != 0 && s.clockMs != kWatchMs;
    stats.watching = s.clockMs == kWatchMs;
    stats.capturing = s.capture.wanted();
    stats.ticks = s.ticks;
    stats.frames = s.frames;
    stats.quality = s.governor.level();
    stats.intervalMs = s.governor.intervalMs();
    stats.frameCostMs = s.governor.cost();
    stats.software = s.software;
    return stats;
}

} // namespace maximus_studio
