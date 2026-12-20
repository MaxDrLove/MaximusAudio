#pragma once
// Draws the karaoke lyrics over a visualizer view with Direct2D and DirectWrite: the themes and animations of
// LyricsLook.h, over the band at the bottom of the view.
#include "Karaoke.h"

#include <d2d1.h>
#include <dwrite.h>

namespace maximus_studio::lyricspaint {

struct Scene {
    ID2D1RenderTarget* target = nullptr; // 96 DPI target, sizes in pixels
    ID2D1SolidColorBrush* brush = nullptr;
    IDWriteFactory* write = nullptr;
    float width = 0.0f, height = 0.0f;
    float bottomMargin = 0.0f;           // free space left under the band
    float seconds = 0.0f;                // clock of the animations
    float bass = 0.0f, energy = 0.0f;    // level of the sound, 0..1
    bool rich = true;                    // halos and full outlines; false when the frame governor lowers the detail
};

struct Style {
    lyricslook::Theme theme = lyricslook::kDefaultTheme;
    lyricslook::Motion motion = lyricslook::kDefaultMotion;
    bool highlight = true; // the sung part takes the theme's second color
};

// Must be called between BeginDraw and EndDraw; leaves the transform and the text antialiasing as it found them.
void Draw(const Scene& scene, const Style& style, const karaoke::CaptionView& caption);
// Drops the cached layouts: before the DirectWrite factory is released.
void Release();

struct Counters {
    unsigned long long lines = 0; // current lines drawn since the program started
    size_t cached = 0;            // layouts held
};
inline constexpr size_t kMaxCachedLayouts = 24;
Counters Statistics();

} // namespace maximus_studio::lyricspaint
