// Implementation of the lyric themes and animation curves declared in LyricsLook.h. Every function is a pure function
// of its arguments (time in milliseconds or seconds, progress 0..1), so it is deterministic and unit-testable; the
// painter calls these each frame on the UI thread. Layout: easing helpers, theme and motion tables, then the poses.
#include "LyricsLook.h"

#include "StudioCore.h"

#include <algorithm>
#include <cmath>
#include <cwctype>

namespace maximus_studio::lyricslook {
namespace {

constexpr float kPi = 3.14159265358979f;

// Clamps to the 0..1 range used by every animation progress value.
float Unit01(float value) { return std::clamp(value, 0.0f, 1.0f); }
// Cubic ease-out: fast start, gentle stop (1 - (1 - t)^3).
float EaseOut(float t) {
    const float k = 1.0f - Unit01(t);
    return 1.0f - k * k * k;
}
// Overshoots by about 10% before settling on 1.
float EaseOutBack(float t) {
    const float k = Unit01(t) - 1.0f, c = 1.70158f;
    return 1.0f + (c + 1.0f) * k * k * k + c * k * k;
}

// Stable pseudo-random number 0..1 for the sparkle `index`.
// An integer hash (multiplicative constants plus xor shifts) instead of rand(), so a given sparkle looks the same on
// every frame; salt picks an independent stream.
float Random(int index, unsigned salt) {
    unsigned h = static_cast<unsigned>(index) * 2654435761u ^ salt * 2246822519u;
    h ^= h >> 15;
    h *= 2246822519u;
    h ^= h >> 13;
    return static_cast<float>(h & 0xFFFFFFu) / 16777216.0f;
}

// One row per Theme, in enum order (the static_assert below checks the count). Columns follow the Look struct:
// name, font, DirectWrite weight, size multiplier, then the colours as 0xRRGGBB (text, sung, upcoming, outline, glow,
// band), band opacity, outline width and constant halo strength. The size multiplier is 0.92 for the monospace
// themes (their glyphs are wider) and slightly above 1 for Candy.
constexpr Look kLooks[] = {
    {TrNoop(L"Classic"), L"Segoe UI Variable Display", 700, 1.00f, 0xFFF8FF, 0xFFD23F, 0xD9CCF2, 0x000000, 0xFFD23F, 0x000000, 0.35f, 0.00f, 0.00f},
    {TrNoop(L"Neon"), L"Segoe UI Variable Display", 600, 1.00f, 0x7DF9FF, 0xFF4DD2, 0x9FB4FF, 0x14002E, 0xFF2BD6, 0x12002A, 0.55f, 0.00f, 0.60f},
    {TrNoop(L"Gold"), L"Georgia", 700, 1.00f, 0xF6E3A1, 0xFFB81C, 0xCDB77A, 0x2A1A00, 0xFFC83D, 0x1E1200, 0.50f, 0.00f, 0.20f},
    {TrNoop(L"Retro"), L"Consolas", 700, 0.92f, 0xFF71CE, 0xFFFB96, 0x01CDFE, 0x3B0F6B, 0x05FFA1, 0x1A0B3B, 0.60f, 0.06f, 0.00f},
    {TrNoop(L"Sunset"), L"Segoe UI Variable Display", 700, 1.00f, 0xFFE0C2, 0xFF6B3D, 0xFFB38A, 0x3A0F2B, 0xFF7A59, 0x3A0F2B, 0.50f, 0.00f, 0.20f},
    {TrNoop(L"Ocean"), L"Segoe UI Variable Display", 600, 1.00f, 0xDDF6FF, 0x2ED0FF, 0x9AD8F0, 0x00203A, 0x2EC4FF, 0x00304F, 0.50f, 0.00f, 0.25f},
    {TrNoop(L"Fire"), L"Segoe UI Variable Display", 700, 1.00f, 0xFFE9A8, 0xFF4A12, 0xFFB066, 0x2A0600, 0xFF3B00, 0x1F0400, 0.55f, 0.00f, 0.50f},
    {TrNoop(L"Ice"), L"Segoe UI Variable Display", 400, 1.00f, 0xF2FBFF, 0x7FD8FF, 0xB5D5E6, 0x0A2A40, 0x9FE6FF, 0x0B2B44, 0.58f, 0.00f, 0.30f},
    {TrNoop(L"Cinema"), L"Arial", 700, 1.00f, 0xFFFFFF, 0xFFE24A, 0xDDDDDD, 0x000000, 0xFFE24A, 0x000000, 0.00f, 0.07f, 0.00f},
    {TrNoop(L"Matrix"), L"Consolas", 700, 0.92f, 0x9CFFB0, 0xE6FFE9, 0x6BE585, 0x001A06, 0x00FF41, 0x000B03, 0.70f, 0.00f, 0.50f},
    {TrNoop(L"Candy"), L"Segoe UI Variable Display", 700, 1.05f, 0xFFD1F0, 0xFF4FB0, 0xC7B8FF, 0x7B2D8E, 0xFF8AD8, 0x4B1F6F, 0.45f, 0.05f, 0.20f},
    {TrNoop(L"Silver"), L"Segoe UI Variable Display", 400, 1.00f, 0xC5CCDD, 0xFFFFFF, 0x9AA3B5, 0x000000, 0xC9D4F0, 0x000000, 0.60f, 0.00f, 0.10f},
};
static_assert(std::size(kLooks) == static_cast<size_t>(Theme::Count));

// Display names of the motions, in Motion enum order. Marked for translation, resolved by the caller.
constexpr const wchar_t* kMotions[] = {
    TrNoop(L"None"),       TrNoop(L"Fade"),    TrNoop(L"Slide"),    TrNoop(L"Zoom"),  TrNoop(L"Beat pulse"), TrNoop(L"Wave"),
    TrNoop(L"Typewriter"), TrNoop(L"Glow"),    TrNoop(L"Shake"),    TrNoop(L"Bouncing ball"), TrNoop(L"Sparkles"),
};
static_assert(std::size(kMotions) == static_cast<size_t>(Motion::Count));

// Sparkles: each lives 650 ms and a new one is born every 55 ms along the sung edge.
constexpr int kSparkLifeMs = 650, kSparkPeriodMs = 55;

bool InRange(wchar_t c, wchar_t first, wchar_t last) { return c >= first && c <= last; }

// Strong right-to-left blocks: Hebrew, Arabic, Syriac, Thaana and related (0590-08FF) plus the presentation forms.
bool StrongRightToLeft(wchar_t c) {
    return InRange(c, 0x0590, 0x08FF) || InRange(c, 0xFB1D, 0xFDFF) || InRange(c, 0xFE70, 0xFEFF);
}

// Characters that can be drawn one by one without shaping problems: Latin, Greek, Cyrillic, punctuation, currency,
// music notes, kana, CJK ideographs, Hangul and full-width forms. Scripts that join letters (Arabic, Indic) or
// reorder them are deliberately absent.
bool Simple(wchar_t c) {
    return InRange(c, 0x0020, 0x024F) || InRange(c, 0x0300, 0x036F) || InRange(c, 0x0370, 0x03FF) || InRange(c, 0x0400, 0x052F) ||
           InRange(c, 0x1E00, 0x1EFF) || InRange(c, 0x2000, 0x206F) || InRange(c, 0x20A0, 0x20CF) || InRange(c, 0x2669, 0x266F) ||
           InRange(c, 0x3000, 0x30FF) || InRange(c, 0x4E00, 0x9FFF) || InRange(c, 0xAC00, 0xD7AF) || InRange(c, 0xFF00, 0xFFEF);
}
} // namespace

// Lookup with a range check so an out-of-range value read from the registry falls back to the default theme.
const Look& LookOf(Theme theme) {
    const int index = static_cast<int>(theme);
    return kLooks[index >= 0 && index < kThemeCount ? index : static_cast<int>(kDefaultTheme)];
}

const wchar_t* MotionName(Motion motion) {
    const int index = static_cast<int>(motion);
    return kMotions[index >= 0 && index < kMotionCount ? index : 0];
}

// Entry animation of a new line: curves over about 160 to 380 ms. Only Fade, Slide and Zoom animate the entry; the
// other motions show the line immediately.
Pose Enter(Motion motion, int ageMs) {
    if (ageMs < 0) return {};
    const float age = static_cast<float>(ageMs);
    switch (motion) {
    case Motion::Fade: return {0.0f, 0.0f, 1.0f, EaseOut(age / 350.0f)};
    case Motion::Slide: return {0.0f, 0.9f * (1.0f - EaseOut(age / 380.0f)), 1.0f, EaseOut(age / 260.0f)};
    case Motion::Zoom: return {0.0f, 0.0f, 0.55f + 0.45f * EaseOutBack(age / 340.0f), EaseOut(age / 160.0f)};
    default: return {};
    }
}

// Exit animation of the replaced line, mirroring Enter: Fade dims it, Slide moves it up by up to 0.9 line heights,
// Zoom grows it by 30 percent while it fades. Other motions return alpha 0, so the old line disappears at once.
Pose Leave(Motion motion, int ageMs) {
    const float age = static_cast<float>(std::max(ageMs, 0));
    switch (motion) {
    case Motion::Fade: return {0.0f, 0.0f, 1.0f, 1.0f - EaseOut(age / 300.0f)};
    case Motion::Slide: return {0.0f, -0.9f * EaseOut(age / 340.0f), 1.0f, 1.0f - EaseOut(age / 300.0f)};
    case Motion::Zoom: return {0.0f, 0.0f, 1.0f + 0.3f * EaseOut(age / 280.0f), 1.0f - EaseOut(age / 260.0f)};
    default: return {0.0f, 0.0f, 1.0f, 0.0f};
    }
}

// Sound-driven motion: Pulse scales by up to 11 percent with the bass; Shake jitters with two sines of unrelated
// frequencies (61 and 47 rad/s) so the path never repeats visibly, and its amplitude grows with bass squared so quiet
// passages stay still.
Pose Idle(Motion motion, float seconds, float bass) {
    bass = Unit01(bass);
    switch (motion) {
    case Motion::Pulse: return {0.0f, 0.0f, 1.0f + 0.11f * bass, 1.0f};
    case Motion::Shake: {
        const float amount = 0.06f * bass * bass;
        return {amount * std::sin(seconds * 61.0f), amount * std::sin(seconds * 47.0f + 1.0f), 1.0f, 1.0f};
    }
    default: return {};
    }
}

// Travelling sine wave: the phase lags by 0.6 rad per glyph, so the wave runs along the line; the energy scales the
// amplitude between 40 and 100 percent of 0.12 line heights.
float Lift(float seconds, int index, float energy) {
    return 0.12f * (0.4f + 0.6f * Unit01(energy)) * std::sin(seconds * 5.0f - static_cast<float>(index) * 0.6f);
}

// LRC has no end times, so the singing duration is estimated: 500 ms plus 75 ms per glyph, kept within 800..9000 ms,
// and never more than 92 percent of the time before the next line (at least 400 ms).
int SingMs(int lineMs, int glyphs) {
    const float span = std::clamp(500.0f + 75.0f * static_cast<float>(std::max(glyphs, 1)), 800.0f, 9000.0f);
    const float room = lineMs > 0 ? 0.92f * static_cast<float>(lineMs) : span;
    return static_cast<int>(std::max(400.0f, std::min(span, room)));
}

float SingProgress(int ageMs, int lineMs, int glyphs) {
    return ageMs <= 0 ? 0.0f : Unit01(static_cast<float>(ageMs) / static_cast<float>(SingMs(lineMs, glyphs)));
}

// Typewriter speed: 250 ms plus 40 ms per glyph (400..3000 ms), but done within 60 percent of the line time so the
// whole line is readable well before the next one starts.
float TypedShare(int ageMs, int lineMs, int glyphs) {
    if (ageMs <= 0) return 0.0f;
    const float typing = std::clamp(250.0f + 40.0f * static_cast<float>(std::max(glyphs, 1)), 400.0f, 3000.0f);
    const float room = lineMs > 0 ? 0.6f * static_cast<float>(lineMs) : typing;
    return Unit01(static_cast<float>(ageMs) / std::max(300.0f, std::min(typing, room)));
}

// Bouncing ball: |sin| gives one bounce per word, touching the words at 0 and peaking between them.
float BallHeight(float progress, int words) { return std::fabs(std::sin(kPi * Unit01(progress) * static_cast<float>(std::max(words, 1)))); }

int WordCount(std::wstring_view text) {
    int words = 0, glyphs = 0;
    bool inside = false;
    for (const wchar_t c : text) {
        const bool space = std::iswspace(c) != 0;
        if (!space) ++glyphs;
        if (!space && !inside) ++words;
        inside = !space;
    }
    // Scripts written without spaces: about one hop every three glyphs.
    return words <= 1 && glyphs > 6 ? glyphs / 3 : std::max(words, 1);
}

// Sparkles are derived statelessly from the line age: sparkle k is born at k * 55 ms, so the frame only has to
// enumerate the indices still alive instead of keeping a particle list. Each gets a random sideways offset, rise
// speed and size from Random(k, salt).
int Sparks(Spark (&out)[kMaxSparks], int ageMs, int lineMs, int glyphs) {
    if (ageMs <= 0) return 0;
    const int singing = SingMs(lineMs, glyphs);
    const int last = std::min(ageMs, singing + kSparkPeriodMs) / kSparkPeriodMs;
    int count = 0;
    for (int k = std::max(0, (ageMs - kSparkLifeMs) / kSparkPeriodMs); k <= last && count < kMaxSparks; ++k) {
        const int born = k * kSparkPeriodMs, age = ageMs - born;
        if (age < 0 || age > kSparkLifeMs) continue;
        const float life = static_cast<float>(age) / static_cast<float>(kSparkLifeMs);
        out[count++] = {Unit01(static_cast<float>(born) / static_cast<float>(singing)), (Random(k, 1) - 0.5f) * 0.6f,
                        -(0.1f + 0.9f * life * (0.5f + Random(k, 2))), (0.5f + 0.5f * Random(k, 3)) * (1.0f - life), 1.0f - life};
    }
    return count;
}

// Unicode first-strong rule in miniature: the first alphabetic character decides the direction of the line.
bool RightToLeft(std::wstring_view text) {
    for (const wchar_t c : text) {
        if (StrongRightToLeft(c)) return true;
        if (std::iswalpha(c)) return false;
    }
    return false;
}

bool CanSplit(std::wstring_view text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](wchar_t c) { return Simple(c) && !StrongRightToLeft(c); });
}

} // namespace maximus_studio::lyricslook
