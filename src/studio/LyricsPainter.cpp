// Direct2D and DirectWrite painter of the karaoke captions, called from the visualizer render loop (UI thread, between
// BeginDraw and EndDraw). Text layouts are expensive, so they are cached per (text, theme, size, slot) in a small LRU
// list. Layout: constants and cache types, layout measuring and fitting, the line, wave, ball, sparkle and cursor
// painters, and finally Draw, which composes the band, the next line, the leaving line and the current line.
#include "LyricsPainter.h"

#include "StudioCore.h"

#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <list>
#include <vector>

namespace maximus_studio::lyricspaint {
namespace {

using lyricslook::Look;
using lyricslook::Motion;
using lyricslook::Pose;
using Microsoft::WRL::ComPtr;

constexpr float kBaseSize = 24.0f;          // font size of the current line when the view is 360 px high
constexpr float kNextRatio = 16.0f / 24.0f; // the next line is smaller
constexpr float kSlack = 1.3f;              // height of a line slot, in font sizes
// Row and cell limits protect against pathological text: more wrapped rows or glyph clusters than this are ignored.
constexpr size_t kMaxRows = 8, kMaxCells = 64;
constexpr float kFits[] = {1.0f, 0.85f, 0.72f, 0.6f, 0.5f}; // sizes tried in turn until a line fits its slot
// Eight unit vectors around a circle (45 degree steps, 0.7071 is the cosine of 45): an outline or halo is drawn by
// stamping the text once in each direction.
constexpr float kDirections[8][2] = {{1, 0}, {0.7071f, 0.7071f}, {0, 1}, {-0.7071f, 0.7071f}, {-1, 0}, {-0.7071f, -0.7071f}, {0, -1}, {0.7071f, -0.7071f}};

// One wrapped line of a layout, in the coordinates of the layout.
struct Row {
    float x0 = 0.0f, x1 = 0.0f, y0 = 0.0f, y1 = 0.0f;
    float width() const { return x1 - x0; }
    float height() const { return y1 - y0; }
};

struct Cell { // one cluster of a line animated glyph by glyph
    ComPtr<IDWriteTextLayout> layout; // null for a space
    float x = 0.0f, width = 0.0f;
};

// Cached DirectWrite layout of one line of text with its measured rows. The key is (text, theme, size, slot width and
// height); `used` is the cache clock at the last hit, which drives the least-recently-used eviction in Make.
struct Entry {
    std::wstring text;
    int theme = 0, size = 0, width = 0, height = 0; // key; size in quarter pixels
    float fontSize = 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    std::vector<Row> rows;
    float total = 0.0f; // sum of the widths of the rows
    bool rtl = false;
    bool cellsBuilt = false;
    std::vector<Cell> cells;
    unsigned used = 0;
};

// Process-wide cache; `clock` advances once per frame and `drawn` counts lines painted (exposed by Statistics).
struct Cache {
    std::list<Entry> entries; // list: pointers stay valid while other entries come and go
    unsigned clock = 0;
    unsigned long long drawn = 0;
};

// Function-local static: created on first use, touched only from the UI thread.
Cache& CacheOf() {
    static Cache cache;
    return cache;
}

// 0xRRGGBB plus alpha to a Direct2D colour; alpha is clamped so animation overshoot cannot produce invalid values.
D2D1_COLOR_F Rgb(uint32_t rgb, float alpha) { return D2D1::ColorF(rgb, std::clamp(alpha, 0.0f, 1.0f)); }

// Visible characters (whitespace excluded): the unit the singing speed is estimated from.
int GlyphCount(const std::wstring& text) {
    return static_cast<int>(std::count_if(text.begin(), text.end(), [](wchar_t c) { return !std::iswspace(c); }));
}

// Adds two poses: offsets add, scales and opacities multiply (an entry animation plus a sound-driven idle one).
Pose Combine(const Pose& a, const Pose& b) { return {a.dx + b.dx, a.dy + b.dy, a.scale * b.scale, a.alpha * b.alpha}; }

// Transform for a pose: scale about the centre (cx, cy), then translate; pose offsets are shares of the line height.
D2D1_MATRIX_3X2_F Place(const Pose& pose, float cx, float cy, float lineHeight) {
    return D2D1::Matrix3x2F::Scale(pose.scale, pose.scale, D2D1::Point2F(cx, cy)) *
           D2D1::Matrix3x2F::Translation(pose.dx * lineHeight, pose.dy * lineHeight);
}

// Computes the wrapped rows of a layout as tight boxes around the real glyphs, without trailing whitespace. The
// layout box is centred, so the text metrics alone would include blank space; hit-testing each line gives the true
// extent that the sung edge, clipping and the wave rely on. Falls back to the overall metrics when hit-testing fails.
void Measure(Entry& e) {
    UINT32 lineCount = 0;
    e.layout->GetLineMetrics(nullptr, 0, &lineCount);
    std::vector<DWRITE_LINE_METRICS> lines(lineCount);
    if (lineCount == 0 || FAILED(e.layout->GetLineMetrics(lines.data(), lineCount, &lineCount))) lines.clear();
    std::vector<DWRITE_HIT_TEST_METRICS> boxes;
    UINT32 position = 0;
    for (const DWRITE_LINE_METRICS& line : lines) {
        const UINT32 length = line.length > line.trailingWhitespaceLength ? line.length - line.trailingWhitespaceLength : 0;
        if (length > 0 && e.rows.size() < kMaxRows) {
            UINT32 count = 0;
            e.layout->HitTestTextRange(position, length, 0.0f, 0.0f, nullptr, 0, &count);
            boxes.resize(count);
            if (count > 0 && SUCCEEDED(e.layout->HitTestTextRange(position, length, 0.0f, 0.0f, boxes.data(), count, &count))) {
                Row row{1e9f, -1e9f, 1e9f, -1e9f};
                for (UINT32 i = 0; i < count; ++i) {
                    row.x0 = std::min(row.x0, boxes[i].left);
                    row.x1 = std::max(row.x1, boxes[i].left + boxes[i].width);
                    row.y0 = std::min(row.y0, boxes[i].top);
                    row.y1 = std::max(row.y1, boxes[i].top + boxes[i].height);
                }
                if (row.x1 > row.x0 && row.y1 > row.y0) e.rows.push_back(row);
            }
        }
        position += line.length;
    }
    if (e.rows.empty()) {
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(e.layout->GetMetrics(&metrics)) && metrics.width > 0.0f && metrics.height > 0.0f)
            e.rows.push_back({metrics.left, metrics.left + metrics.width, metrics.top, metrics.top + metrics.height});
    }
    e.total = 0.0f;
    for (const Row& row : e.rows) e.total += row.width();
}

// Text format of a theme at a given pixel size. Returns null on failure so callers can skip the line quietly.
ComPtr<IDWriteTextFormat> FormatOf(IDWriteFactory* write, const Look& look, float size) {
    ComPtr<IDWriteTextFormat> format;
    if (FAILED(write->CreateTextFormat(look.font, nullptr, static_cast<DWRITE_FONT_WEIGHT>(look.weight), DWRITE_FONT_STYLE_NORMAL,
                                       DWRITE_FONT_STRETCH_NORMAL, size, UiLocaleName().c_str(), &format)))
        format.Reset();
    return format;
}

// Cache lookup; a hit stamps the entry with the current clock so it is the last to be evicted.
Entry* Find(Cache& cache, const std::wstring& text, int theme, int size, int width, int height) {
    for (Entry& e : cache.entries) {
        if (e.theme == theme && e.size == size && e.width == width && e.height == height && e.text == text) {
            e.used = cache.clock;
            return &e;
        }
    }
    return nullptr;
}

// Builds, measures and caches a layout (wrapped, centred, right-to-left aware). When the cache is full the least
// recently used entry is dropped first. `key` is the size in quarter pixels, so equal sizes compare as integers.
Entry* Make(Cache& cache, IDWriteFactory* write, const Look& look, int theme, const std::wstring& text, float size, int key, int width,
            int height) {
    ComPtr<IDWriteTextFormat> format = FormatOf(write, look, size);
    if (!format) return nullptr;
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    Entry e;
    e.text = text;
    e.theme = theme;
    e.size = key;
    e.width = width;
    e.height = height;
    e.fontSize = size;
    e.rtl = lyricslook::RightToLeft(text);
    if (FAILED(write->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format.Get(), static_cast<float>(width),
                                       static_cast<float>(height), &e.layout)))
        return nullptr;
    if (e.rtl) e.layout->SetReadingDirection(DWRITE_READING_DIRECTION_RIGHT_TO_LEFT);
    Measure(e);
    if (e.rows.empty()) return nullptr;
    if (cache.entries.size() >= kMaxCachedLayouts)
        cache.entries.erase(std::min_element(cache.entries.begin(), cache.entries.end(),
                                             [](const Entry& a, const Entry& b) { return a.used < b.used; }));
    e.used = cache.clock;
    cache.entries.push_back(std::move(e));
    return &cache.entries.back();
}

// The layout of `text` in a `width` x `height` slot at `base` pixels, smaller until it needs at most `maxRows` lines.
Entry* Fit(const Scene& scene, const Look& look, int theme, const std::wstring& text, float base, float width, float height, size_t maxRows) {
    Cache& cache = CacheOf();
    Entry* result = nullptr;
    const int w = static_cast<int>(width), h = static_cast<int>(height);
    for (const float factor : kFits) {
        const float size = std::max(4.0f, base * factor);
        const int key = static_cast<int>(std::lround(size * 4.0f));
        Entry* e = Find(cache, text, theme, key, w, h);
        if (!e) e = Make(cache, scene.write, look, theme, text, size, key, w, h);
        if (!e) break;
        result = e;
        if (e->rows.size() <= maxRows) break;
    }
    return result;
}

// Clusters of a one-row line, each with its own layout, for the "wave": false when the line cannot be split safely.
bool BuildCells(const Scene& scene, const Look& look, Entry& e) {
    if (e.cellsBuilt) return !e.cells.empty();
    e.cellsBuilt = true;
    if (e.rows.size() != 1 || e.rtl || !lyricslook::CanSplit(e.text)) return false;
    UINT32 count = 0;
    e.layout->GetClusterMetrics(nullptr, 0, &count);
    if (count == 0 || count > kMaxCells) return false;
    std::vector<DWRITE_CLUSTER_METRICS> metrics(count);
    if (FAILED(e.layout->GetClusterMetrics(metrics.data(), count, &count))) return false;
    ComPtr<IDWriteTextFormat> format = FormatOf(scene.write, look, e.fontSize);
    if (!format) return false;
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    std::vector<Cell> cells;
    float x = e.rows.front().x0;
    UINT32 position = 0;
    for (UINT32 i = 0; i < count; ++i) {
        Cell cell;
        cell.x = x;
        cell.width = metrics[i].width;
        if (!metrics[i].isWhitespace &&
            FAILED(scene.write->CreateTextLayout(e.text.c_str() + position, metrics[i].length, format.Get(), 4.0f * e.fontSize + 64.0f,
                                                 e.rows.front().height(), &cell.layout)))
            return false;
        x += metrics[i].width;
        position += metrics[i].length;
        cells.push_back(std::move(cell));
    }
    e.cells = std::move(cells);
    return true;
}

// Where the sung edge is after `progress` of the line: the row it is on and its x in the layout.
bool EdgeOf(const Entry& e, float progress, size_t& rowIndex, float& x) {
    float left = std::clamp(progress, 0.0f, 1.0f) * e.total;
    for (size_t i = 0; i < e.rows.size(); ++i) {
        const Row& row = e.rows[i];
        if (left <= row.width() || i + 1 == e.rows.size()) {
            const float share = std::clamp(left / std::max(row.width(), 1.0f), 0.0f, 1.0f);
            rowIndex = i;
            x = e.rtl ? row.x1 - share * row.width() : row.x0 + share * row.width();
            return true;
        }
        left -= row.width();
    }
    return false;
}

// Per-line paint parameters. Positions are in the target's pixels; `k` scales offsets with the view size.
struct Args {
    float x = 0.0f, y = 0.0f;       // top left corner of the layout
    float k = 1.0f;                 // size of the view: offsets of shadows and outlines
    float alpha = 1.0f;
    uint32_t color = 0xFFFFFF, sungColor = 0xFFFFFF;
    float sung = 0.0f;              // sung share of the line; 0 draws it all in `color`
    float visible = 1.0f;           // shown share of the line (typewriter)
    float halo = 0.0f;
};

// Draws the layout once in a solid colour; NO_SNAP keeps the glyphs at sub-pixel positions so animated text does not
// jitter from pixel to pixel.
void Fill(const Scene& scene, IDWriteTextLayout* layout, float x, float y, uint32_t rgb, float alpha) {
    scene.brush->SetColor(Rgb(rgb, alpha));
    scene.target->DrawTextLayout(D2D1::Point2F(x, y), layout, scene.brush, D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
}

// What goes under the letters: the halo, then the outline or the shadow.
void Backdrop(const Scene& scene, const Look& look, IDWriteTextLayout* layout, float x, float y, float fontSize, const Args& a, bool halo) {
    // Halo: up to three rings of eight offset copies with falling opacity, a cheap blur-free glow. Fewer rings and
    // half the outline copies are used when the frame governor lowers the detail (scene.rich is false).
    if (halo && scene.rich && a.halo > 0.01f) {
        const float level = std::min(a.halo, 2.2f);
        constexpr float radii[3] = {0.05f, 0.12f, 0.22f}, weights[3] = {0.16f, 0.09f, 0.05f};
        const int rings = level >= 0.6f ? 3 : 2;
        for (int ring = 0; ring < rings; ++ring)
            for (const auto& d : kDirections)
                Fill(scene, layout, x + d[0] * radii[ring] * fontSize, y + d[1] * radii[ring] * fontSize, look.glow, a.alpha * weights[ring] * level);
    }
    if (look.outlineWidth > 0.0f) {
        const float radius = look.outlineWidth * fontSize;
        for (int i = 0; i < 8; i += scene.rich ? 1 : 2) Fill(scene, layout, x + kDirections[i][0] * radius, y + kDirections[i][1] * radius, look.outline, a.alpha);
    } else {
        const float shift = 1.5f * a.k;
        Fill(scene, layout, x + shift, y + shift, look.outline, a.alpha * 0.75f);
    }
}

// A line as a whole, wrapped on its rows: the sung part (left of the edge, or right of it for right-to-left text) in
// `sungColor`, the rest in `color`, nothing beyond the typed part.
void PaintLine(const Scene& scene, const Look& look, Entry& e, const Args& a) {
    auto* t = scene.target;
    // Clips are padded by half the font size (over) so outlines, shadows and the halo that overhang the row boxes
    // are not cut at the edges.
    const float over = 0.5f * e.fontSize;
    const bool clipped = e.rows.size() > 1 || a.visible < 1.0f;
    float sungLeft = a.sung * e.total, visibleLeft = a.visible * e.total;
    IDWriteTextLayout* layout = e.layout.Get();
    for (size_t i = 0; i < e.rows.size(); ++i) {
        const Row& row = e.rows[i];
        // Progress is spread over the rows in reading order: each row consumes its width from the shares left. The
        // sung part is the left side of the split for left-to-right text and the right side for right-to-left.
        const float w = std::max(row.width(), 1.0f);
        const float visible = std::clamp(visibleLeft / w, 0.0f, 1.0f);
        const float sung = std::min(std::clamp(sungLeft / w, 0.0f, 1.0f), visible);
        sungLeft = std::max(0.0f, sungLeft - w);
        visibleLeft = std::max(0.0f, visibleLeft - w);
        if (visible <= 0.0f) continue;
        const float top = row.y0 - (i == 0 ? over : 0.0f), bottom = row.y1 + (i + 1 == e.rows.size() ? over : 0.0f);
        float left = row.x0 - over, right = row.x1 + over, split;
        if (e.rtl) {
            if (visible < 1.0f) left = row.x1 - visible * w;
            split = row.x1 - sung * w;
        } else {
            if (visible < 1.0f) right = row.x0 + visible * w;
            split = row.x0 + sung * w;
        }
        if (clipped) t->PushAxisAlignedClip(D2D1::RectF(a.x + left, a.y + top, a.x + right, a.y + bottom), D2D1_ANTIALIAS_MODE_ALIASED);
        Backdrop(scene, look, layout, a.x, a.y, e.fontSize, a, a.halo > 0.0f);
        const auto paint = [&](float from, float to, uint32_t rgb) {
            if (to - from < 0.5f) return;
            t->PushAxisAlignedClip(D2D1::RectF(a.x + from, a.y + top, a.x + to, a.y + bottom), D2D1_ANTIALIAS_MODE_ALIASED);
            Fill(scene, layout, a.x, a.y, rgb, a.alpha);
            t->PopAxisAlignedClip();
        };
        if (sung <= 0.0f || a.sungColor == a.color) {
            Fill(scene, layout, a.x, a.y, a.color, a.alpha);
        } else if (sung >= visible) {
            Fill(scene, layout, a.x, a.y, a.sungColor, a.alpha);
        } else if (e.rtl) {
            paint(split, right, a.sungColor);
            paint(left, split, a.color);
        } else {
            paint(left, split, a.sungColor);
            paint(split, right, a.color);
        }
        if (clipped) t->PopAxisAlignedClip();
    }
}

// The same line clusters at a time, each lifted by the wave.
void PaintCells(const Scene& scene, const Look& look, const Entry& e, const Args& a) {
    const Row& row = e.rows.front();
    const float lineHeight = row.height();
    int index = 0;
    for (const Cell& cell : e.cells) {
        if (!cell.layout) { ++index; continue; }
        const float lift = lyricslook::Lift(scene.seconds, index, scene.energy) * lineHeight;
        const float x = a.x + cell.x, y = a.y + row.y0 + lift;
        const bool sung = a.sung > 0.0f && (cell.x + cell.width * 0.5f - row.x0) / std::max(row.width(), 1.0f) <= a.sung;
        IDWriteTextLayout* layout = cell.layout.Get();
        if (look.outlineWidth > 0.0f) {
            const float radius = look.outlineWidth * e.fontSize;
            for (int i = 0; i < 8; i += 2) Fill(scene, layout, x + kDirections[i][0] * radius, y + kDirections[i][1] * radius, look.outline, a.alpha);
        } else {
            Fill(scene, layout, x + 1.5f * a.k, y + 1.5f * a.k, look.outline, a.alpha * 0.75f);
        }
        Fill(scene, layout, x, y, sung ? a.sungColor : a.color, a.alpha);
        ++index;
    }
}

// Karaoke ball: a dot that hops along the sung edge, one hop per word. It sits above the text and rises up to 70
// percent of the row height; the glow disc, the main disc and a small highlight give it a round look.
void DrawBall(const Scene& scene, const Look& look, const Entry& e, const Args& a, float progress, float alpha) {
    size_t index = 0;
    float x = 0.0f;
    if (!EdgeOf(e, progress, index, x)) return;
    const Row& row = e.rows[index];
    const float radius = std::max(2.0f, 0.13f * row.height());
    const float hop = lyricslook::BallHeight(progress, lyricslook::WordCount(e.text));
    const D2D1_POINT_2F center = D2D1::Point2F(a.x + x, a.y + row.y0 + 0.14f * row.height() - radius - hop * 0.7f * row.height());
    auto* t = scene.target;
    scene.brush->SetColor(Rgb(look.glow, 0.3f * alpha));
    t->FillEllipse(D2D1::Ellipse(center, 1.9f * radius, 1.9f * radius), scene.brush);
    scene.brush->SetColor(Rgb(look.sung, alpha));
    t->FillEllipse(D2D1::Ellipse(center, radius, radius), scene.brush);
    scene.brush->SetColor(Rgb(0xFFFFFF, 0.8f * alpha));
    t->FillEllipse(D2D1::Ellipse(D2D1::Point2F(center.x - 0.3f * radius, center.y - 0.3f * radius), 0.3f * radius, 0.3f * radius), scene.brush);
}

// Sparkle stars (a plus and a smaller cross) thrown from the sung edge; positions come from lyricslook::Sparks and
// are expressed in row heights, so they scale with the font.
void DrawSparkles(const Scene& scene, const Look& look, const Entry& e, const Args& a, const karaoke::CaptionView& caption, int glyphs) {
    lyricslook::Spark sparks[lyricslook::kMaxSparks];
    const int count = lyricslook::Sparks(sparks, caption.ageMs, caption.lineMs, glyphs);
    auto* t = scene.target;
    for (int i = 0; i < count; ++i) {
        size_t index = 0;
        float x = 0.0f;
        if (!EdgeOf(e, sparks[i].at, index, x)) continue;
        const Row& row = e.rows[index];
        const float h = row.height(), radius = 0.2f * h * sparks[i].size;
        const float cx = a.x + x + sparks[i].dx * h, cy = a.y + row.y0 + 0.5f * h + sparks[i].dy * h;
        const float alpha = sparks[i].alpha * a.alpha;
        scene.brush->SetColor(Rgb(0xFFFFFF, alpha));
        t->DrawLine(D2D1::Point2F(cx - radius, cy), D2D1::Point2F(cx + radius, cy), scene.brush, std::max(1.0f, 1.3f * a.k));
        t->DrawLine(D2D1::Point2F(cx, cy - radius), D2D1::Point2F(cx, cy + radius), scene.brush, std::max(1.0f, 1.3f * a.k));
        scene.brush->SetColor(Rgb(look.sung, 0.8f * alpha));
        const float d = 0.55f * radius;
        t->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), scene.brush, std::max(1.0f, a.k));
        t->DrawLine(D2D1::Point2F(cx - d, cy + d), D2D1::Point2F(cx + d, cy - d), scene.brush, std::max(1.0f, a.k));
    }
}

// Typewriter caret at the end of the typed text. While typing it is solid; once the line is complete it blinks
// (visible for the first 0.55 s of each 0.9 s period).
void DrawCursor(const Scene& scene, const Look& look, const Entry& e, const Args& a, float typed) {
    const bool typing = typed < 1.0f;
    if (!typing && std::fmod(scene.seconds, 0.9f) > 0.55f) return;
    size_t index = 0;
    float x = 0.0f;
    if (!EdgeOf(e, typed, index, x)) return;
    const Row& row = e.rows[index];
    const float half = std::max(1.0f, a.k);
    scene.brush->SetColor(Rgb(look.sung, a.alpha));
    scene.target->FillRectangle(D2D1::RectF(a.x + x - half, a.y + row.y0 + 0.12f * row.height(), a.x + x + half, a.y + row.y1 - 0.12f * row.height()), scene.brush);
}

} // namespace

// Paints one frame of the captions. Vertical layout, from the bottom: margin, a band holding the current line (two
// slots: up to two rows) and, below it, the next line (one smaller slot). All sizes scale with the view height
// relative to 360 px (clamped to 0.6..3) so the text keeps its proportions on any size. The transform and text
// antialiasing are replaced for the frame (grayscale, since ClearType needs an opaque background) and restored at
// the end. Paint order: band, next line, line leaving, current line, then the extras of the active motion.
void Draw(const Scene& scene, const Style& style, const karaoke::CaptionView& caption) {
    if (!scene.target || !scene.brush || !scene.write || caption.current.empty() || scene.width < 40.0f || scene.height < 40.0f) return;
    Cache& cache = CacheOf();
    ++cache.clock;
    const Look& look = lyricslook::LookOf(style.theme);
    const int theme = static_cast<int>(style.theme);
    const Motion motion = style.motion;
    const float k = std::clamp(scene.height / 360.0f, 0.6f, 3.0f);
    const float pad = 8.0f * k, slotCurrent = kBaseSize * kSlack * k;
    const float slotNext = caption.next.empty() ? 0.0f : kBaseSize * kNextRatio * kSlack * k;
    const float bandBottom = scene.height - scene.bottomMargin, bandTop = bandBottom - (2.0f * pad + 2.0f * slotCurrent + slotNext);
    const float side = 16.0f * k, boxWidth = std::max(40.0f, scene.width - 2.0f * side);
    const float currentTop = bandTop + pad, nextTop = currentTop + 2.0f * slotCurrent;
    const float centerX = side + boxWidth / 2.0f, centerY = currentTop + slotCurrent;

    auto* t = scene.target;
    D2D1_MATRIX_3X2_F saved;
    t->GetTransform(&saved);
    const D2D1_TEXT_ANTIALIAS_MODE antialiasing = t->GetTextAntialiasMode();
    t->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    t->SetTransform(D2D1::Matrix3x2F::Identity());

    if (look.bandAlpha > 0.0f) {
        scene.brush->SetColor(Rgb(look.band, look.bandAlpha));
        t->FillRectangle(D2D1::RectF(0.0f, bandTop, scene.width, bandBottom), scene.brush);
    }
    const uint32_t sungColor = style.highlight ? look.sung : look.text;

    if (slotNext > 0.0f) {
        if (Entry* e = Fit(scene, look, theme, caption.next, kBaseSize * kNextRatio * look.size * k, boxWidth, slotNext, 1)) {
            Args a;
            a.x = side;
            a.y = nextTop;
            a.k = k;
            a.alpha = 0.75f;
            a.color = a.sungColor = look.upcoming;
            PaintLine(scene, look, *e, a);
        }
    }

    // The previous line plays its exit animation only during the first kEnterMs of the new line, mirroring Enter.
    const float currentSize = kBaseSize * look.size * k;
    if (!caption.previous.empty() && caption.ageMs >= 0 && caption.ageMs < lyricslook::kEnterMs) {
        const Pose leave = lyricslook::Leave(motion, caption.ageMs);
        if (leave.alpha > 0.01f) {
            if (Entry* e = Fit(scene, look, theme, caption.previous, currentSize, boxWidth, 2.0f * slotCurrent, 2)) {
                Args a;
                a.x = side;
                a.y = currentTop;
                a.k = k;
                a.alpha = leave.alpha;
                a.color = a.sungColor = sungColor;
                t->SetTransform(Place(leave, centerX, centerY, e->rows.front().height()));
                PaintLine(scene, look, *e, a);
                t->SetTransform(D2D1::Matrix3x2F::Identity());
            }
        }
    }

    // The current line: entry and idle poses are combined; it is skipped while fully transparent (not entered yet).
    // The wave needs per-glyph layouts; when the line cannot be split it falls back to a gentle whole-line bob.
    const int age = caption.ageMs;
    const int glyphs = std::max(1, GlyphCount(caption.current));
    Pose pose = Combine(lyricslook::Enter(motion, age), lyricslook::Idle(motion, scene.seconds, scene.bass));
    Entry* e = pose.alpha > 0.01f ? Fit(scene, look, theme, caption.current, currentSize, boxWidth, 2.0f * slotCurrent, 2) : nullptr;
    if (e) {
        const float progress = age < 0 ? 0.0f : lyricslook::SingProgress(age, caption.lineMs, glyphs);
        const float typed = motion == Motion::Typewriter && age >= 0 ? lyricslook::TypedShare(age, caption.lineMs, glyphs) : 1.0f;
        Args a;
        a.x = side;
        a.y = currentTop;
        a.k = k;
        a.alpha = pose.alpha;
        a.color = look.text;
        a.sungColor = sungColor;
        a.sung = style.highlight ? progress : 0.0f;
        a.visible = typed;
        a.halo = motion == Motion::Glow ? (std::max(look.halo, 0.6f) + 0.4f) * (0.75f + scene.bass) : look.halo;
        const float lineHeight = e->rows.front().height();
        const bool cells = motion == Motion::Wave && BuildCells(scene, look, *e);
        if (motion == Motion::Wave && !cells) pose.dy += 0.5f * lyricslook::Lift(scene.seconds, 0, scene.energy);
        t->SetTransform(Place(pose, centerX, centerY, lineHeight));
        if (cells) PaintCells(scene, look, *e, a);
        else PaintLine(scene, look, *e, a);
        if (age >= 0) {
            if (motion == Motion::Ball && progress < 1.0f) DrawBall(scene, look, *e, a, progress, pose.alpha * std::min(1.0f, (1.0f - progress) * 12.0f));
            else if (motion == Motion::Sparkles) DrawSparkles(scene, look, *e, a, caption, glyphs);
            else if (motion == Motion::Typewriter && age < 6000) DrawCursor(scene, look, *e, a, typed);
        }
        t->SetTransform(D2D1::Matrix3x2F::Identity());
        ++cache.drawn;
    }

    t->SetTransform(saved);
    t->SetTextAntialiasMode(antialiasing);
}

// Diagnostics for the visualizer overlay and tests: lines painted so far and layouts currently cached.
Counters Statistics() {
    const Cache& cache = CacheOf();
    return {cache.drawn, cache.entries.size()};
}

void Release() { CacheOf().entries.clear(); }

} // namespace maximus_studio::lyricspaint
