#pragma once
// Look of the karaoke lyrics: themes (fonts, colors) and animations (motion of the lines). Pure data and math with no
// drawing, so it can be tested offline; LyricsPainter.cpp draws with it.
#include <cstdint>
#include <string_view>

namespace maximus_studio::lyricslook {

// Persisted as numbers (HKCU\Software\MaximusAudio\Karaoke): append new values at the end.
enum class Theme { Classic, Neon, Gold, Retro, Sunset, Ocean, Fire, Ice, Cinema, Matrix, Candy, Silver, Count };
enum class Motion { None, Fade, Slide, Zoom, Pulse, Wave, Typewriter, Glow, Shake, Ball, Sparkles, Count };

inline constexpr int kThemeCount = static_cast<int>(Theme::Count);
inline constexpr int kMotionCount = static_cast<int>(Motion::Count);
inline constexpr Theme kDefaultTheme = Theme::Classic;
inline constexpr Motion kDefaultMotion = Motion::None;

struct Look {
    const wchar_t* name; // text of the theme, to translate
    const wchar_t* font;
    int weight;          // DirectWrite weight: 400 regular, 600 semi-bold, 700 bold
    float size;          // multiplier of the base size
    uint32_t text, sung, upcoming, outline, glow, band; // 0xRRGGBB: line, sung part, next line, outline and shadow, halo, band
    float bandAlpha;     // 0: no band
    float outlineWidth;  // share of the font size; 0: a soft shadow only
    float halo;          // share of the glow always shown around the text (neon themes)
};
const Look& LookOf(Theme theme); // an unknown theme gives the default one
const wchar_t* MotionName(Motion motion); // text to translate

// Share of a line height. dx and dy move the line (dy < 0: up), scale grows it around its center.
struct Pose {
    float dx = 0.0f, dy = 0.0f, scale = 1.0f, alpha = 1.0f;
};
inline constexpr int kEnterMs = 380;
// The new line, `ageMs` after it started (negative: not started, no animation).
Pose Enter(Motion motion, int ageMs);
// The line that has just been replaced, `ageMs` after the new one started; alpha 0 once gone or with no animation.
Pose Leave(Motion motion, int ageMs);
// Motion of the whole line driven by the sound (bass and energy 0..1) at `seconds` of the clock.
Pose Idle(Motion motion, float seconds, float bass);
// Vertical lift of the glyph `index` of a line ("wave"), share of the line height.
float Lift(float seconds, int index, float energy);

// Duration the singing of a line is assumed to take: its length, within the time left before the next line (0: unknown).
int SingMs(int lineMs, int glyphs);
float SingProgress(int ageMs, int lineMs, int glyphs); // 0..1: sung share of the line
float TypedShare(int ageMs, int lineMs, int glyphs);   // 0..1: share of the line already typed
float BallHeight(float progress, int words);            // 0 on the words, 1 between two of them
int WordCount(std::wstring_view text);

// Sparkles thrown by the sung edge: born where the singing was at `at` (0..1), they rise and fade. Offsets in line heights.
struct Spark {
    float at = 0.0f, dx = 0.0f, dy = 0.0f, size = 0.0f, alpha = 0.0f;
};
inline constexpr int kMaxSparks = 16;
int Sparks(Spark (&out)[kMaxSparks], int ageMs, int lineMs, int glyphs);

bool RightToLeft(std::wstring_view text); // the first letter with a direction reads right to left
// Glyph-by-glyph animation is safe: no script whose letters join or reorder.
bool CanSplit(std::wstring_view text);

} // namespace maximus_studio::lyricslook
