// Offline checks of the visualizer: the frame governor, the color themes, the look of the karaoke lyrics, the cost of a frame
// of every style, the behavior of the frame clock (idle when hidden or minimized, responsiveness) and the visual mode of the
// video panel. No audio device is needed: without a capture the panels play a built-in demo loop.
// With `--shots <directory>` it also writes a PNG of every style and of the lyrics looks, for a visual review.
#include <windows.h>

#include "FrameBudget.h"
#include "IsolatedRun.h"
#include "Karaoke.h"
#include "LyricsLook.h"
#include "LyricsPainter.h"
#include "StudioCore.h"
#include "VideoPanel.h"

#include <psapi.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace {
using maximus_studio::FrameGovernor;
using maximus_studio::kLowestVisualQuality;
using maximus_studio::VisualDetailOf;
using maximus_studio::VisualizerStatistics;
using maximus_studio::VisualizerStyle;
namespace video = maximus_studio::video;
using Clock = std::chrono::steady_clock;

int g_failures = 0;
bool g_rendering = false; // a frame could be drawn here: without a usable Direct2D target the frame checks are skipped

void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
}

// A check that reports the measured values.
void Expect(bool ok, const char* what, const char* format, ...) {
    if (ok) return;
    char detail[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(detail, sizeof(detail), format, args);
    va_end(args);
    std::fprintf(stderr, "FAIL: %s (%s)\n", what, detail);
    ++g_failures;
}

double Percentile(std::vector<double> values, double share) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    return values[std::min(values.size() - 1, static_cast<size_t>(share * static_cast<double>(values.size())))];
}

// The ready-made color themes: distinct, recognized by their colors, readable on their own dark background.
void ColorThemes() {
    using maximus_studio::VisualizerPalette;
    const auto& themes = maximus_studio::VisualizerThemes();
    Check(themes.size() >= 8, "themes: a choice of ready-made color sets");
    const auto luma = [](COLORREF c) { return 0.2126 * GetRValue(c) + 0.7152 * GetGValue(c) + 0.0722 * GetBValue(c); };
    for (size_t i = 0; i < themes.size(); ++i) {
        const auto& theme = themes[i];
        const std::string name = "themes: " + std::to_string(i);
        Check(theme.name && *theme.name, (name + " has a name").c_str());
        Check(maximus_studio::MatchVisualizerTheme(theme.palette) == static_cast<int>(i), (name + " is recognized by its colors").c_str());
        Expect(luma(theme.palette.colors[VisualizerPalette::Background]) <= 40.0, (name + " has a dark background").c_str(), "luma %.0f",
               luma(theme.palette.colors[VisualizerPalette::Background]));
        for (const auto slot : {VisualizerPalette::Low, VisualizerPalette::Middle, VisualizerPalette::High})
            Expect(luma(theme.palette.colors[slot]) >= 50.0, (name + " has a gradient readable on its background").c_str(), "slot %d luma %.0f",
                   static_cast<int>(slot), luma(theme.palette.colors[slot]));
        Expect(luma(theme.palette.colors[VisualizerPalette::Accent]) >= 150.0, (name + " has a bright accent").c_str(), "luma %.0f",
               luma(theme.palette.colors[VisualizerPalette::Accent]));
        for (size_t j = 0; j < i; ++j)
            Check(std::wstring(theme.name) != themes[j].name && theme.palette != themes[j].palette,
                  (name + " differs from the other themes").c_str());
    }
    VisualizerPalette changed = themes[0].palette;
    changed.animated = !changed.animated;
    Check(maximus_studio::MatchVisualizerTheme(changed) == -1, "themes: other colors match no theme");
}

// The themes and animations of the karaoke lyrics: readable, distinct, settled once a line has come in, bounded.
void LyricsLooks() {
    namespace look = maximus_studio::lyricslook;
    const auto luma = [](uint32_t c) { return 0.2126 * ((c >> 16) & 0xFF) + 0.7152 * ((c >> 8) & 0xFF) + 0.0722 * (c & 0xFF); };
    const auto distance = [](uint32_t a, uint32_t b) {
        double sum = 0.0;
        for (const int shift : {16, 8, 0}) {
            const double d = static_cast<double>(static_cast<int>((a >> shift) & 0xFF) - static_cast<int>((b >> shift) & 0xFF));
            sum += d * d;
        }
        return std::sqrt(sum);
    };
    const auto settled = [](const look::Pose& p) {
        return std::fabs(p.dx) < 1e-3f && std::fabs(p.dy) < 1e-3f && std::fabs(p.scale - 1.0f) < 1e-3f && std::fabs(p.alpha - 1.0f) < 1e-3f;
    };

    Check(look::kThemeCount >= 10 && look::kMotionCount >= 8, "lyrics: a choice of themes and animations");
    Check(&look::LookOf(static_cast<look::Theme>(-1)) == &look::LookOf(look::kDefaultTheme) &&
              &look::LookOf(look::Theme::Count) == &look::LookOf(look::kDefaultTheme),
          "lyrics: an unknown theme gives the default one");
    for (int i = 0; i < look::kThemeCount; ++i) {
        const look::Look& theme = look::LookOf(static_cast<look::Theme>(i));
        const std::string name = "lyrics theme " + std::to_string(i);
        Check(theme.name && *theme.name && theme.font && *theme.font, (name + " has a name and a font").c_str());
        Expect(std::fabs(luma(theme.text) - luma(theme.outline)) >= 100.0, (name + " is readable over its outline").c_str(), "luma %.0f over %.0f",
               luma(theme.text), luma(theme.outline));
        Expect(distance(theme.text, theme.sung) >= 60.0, (name + " shows the sung part").c_str(), "distance %.0f", distance(theme.text, theme.sung));
        Check(theme.size >= 0.8f && theme.size <= 1.2f && theme.weight >= 100 && theme.weight <= 900 && theme.bandAlpha >= 0.0f &&
                  theme.bandAlpha <= 1.0f && theme.outlineWidth >= 0.0f && theme.outlineWidth < 0.2f && theme.halo >= 0.0f && theme.halo <= 1.5f,
              (name + " has sane metrics").c_str());
        for (int j = 0; j < i; ++j) {
            const look::Look& other = look::LookOf(static_cast<look::Theme>(j));
            Check(std::wstring(theme.name) != other.name && !(theme.text == other.text && theme.sung == other.sung && theme.band == other.band),
                  (name + " differs from the other themes").c_str());
        }
    }

    std::vector<std::wstring> names;
    for (int i = 0; i < look::kMotionCount; ++i) {
        const auto motion = static_cast<look::Motion>(i);
        const std::string name = "lyrics animation " + std::to_string(i);
        const std::wstring label = look::MotionName(motion);
        Check(!label.empty() && std::find(names.begin(), names.end(), label) == names.end(), (name + " has a name of its own").c_str());
        names.push_back(label);
        const bool enters = motion == look::Motion::Fade || motion == look::Motion::Slide || motion == look::Motion::Zoom;
        Check(settled(look::Enter(motion, look::kEnterMs)) && settled(look::Enter(motion, look::kEnterMs * 20)), (name + " settles once the line has come in").c_str());
        Check(settled(look::Enter(motion, -1)), (name + " does not move a line that has not started").c_str());
        Check(!enters || !settled(look::Enter(motion, 0)), (name + " starts away from the resting place").c_str());
        Check(look::Leave(motion, look::kEnterMs).alpha < 0.01f, (name + " has gone by the end of the entry").c_str());
        Check(look::Leave(motion, 0).alpha == (enters ? 1.0f : 0.0f), (name + " keeps the old line only if it animates").c_str());
        Check(settled(look::Idle(motion, 1.7f, 0.0f)), (name + " does not move a quiet line").c_str());
        bool bounded = true;
        for (float t = 0.0f; t < 4.0f; t += 0.05f) {
            const look::Pose loud = look::Idle(motion, t, 1.0f);
            bounded = bounded && std::fabs(loud.dx) <= 0.07f && std::fabs(loud.dy) <= 0.07f && loud.scale >= 1.0f && loud.scale <= 1.12f && loud.alpha == 1.0f;
        }
        Check(bounded, (name + " stays within bounds on a loud sound").c_str());
    }
    Check(look::Idle(look::Motion::Pulse, 0.0f, 1.0f).scale > 1.05f && look::Idle(look::Motion::Pulse, 0.0f, 9.0f).scale <= 1.12f,
          "lyrics: the beat pulse follows the bass and clamps it");
    Check(look::Idle(look::Motion::Shake, 0.3f, 1.0f).dx != 0.0f, "lyrics: the shake moves on the bass");
    Check(!settled(look::Idle(look::Motion::Pulse, 0.0f, 1.0f)) && settled(look::Idle(look::Motion::Slide, 0.0f, 1.0f)),
          "lyrics: only the pulse and the shake follow the bass");

    int bad = 0;
    for (const int glyphs : {1, 12, 40})
        for (const int lineMs : {0, 1500, 3200, 12000}) {
            float sung = 0.0f, typed = 0.0f;
            for (int age = -200; age <= 14000; age += 50) {
                const float s = look::SingProgress(age, lineMs, glyphs), t = look::TypedShare(age, lineMs, glyphs);
                if (s < sung || t < typed || s < 0.0f || s > 1.0f || t < 0.0f || t > 1.0f || (age <= 0 && (s != 0.0f || t != 0.0f))) ++bad;
                sung = s;
                typed = t;
            }
            if (lineMs >= 1500 && (look::SingProgress(lineMs, lineMs, glyphs) != 1.0f || look::TypedShare(lineMs * 6 / 10 + 1, lineMs, glyphs) != 1.0f)) ++bad;
            if (look::SingMs(lineMs, glyphs) < 400 || look::SingMs(lineMs, glyphs) > 9000) ++bad;
        }
    Expect(bad == 0, "lyrics: the sung and typed shares grow from 0 to 1 within the line", "%d violations", bad);
    bad = 0;
    for (int words = 1; words <= 9; ++words)
        for (float p = 0.0f; p <= 1.0f; p += 0.01f) {
            const float h = look::BallHeight(p, words);
            if (h < 0.0f || h > 1.0f) ++bad;
        }
    Expect(bad == 0 && look::BallHeight(0.0f, 4) == 0.0f && look::BallHeight(1.0f, 4) < 0.01f && look::BallHeight(0.5f, 1) > 0.99f,
           "lyrics: the ball lands on every word", "%d violations", bad);
    Check(look::WordCount(L"Sing along with me") == 4 && look::WordCount(L"  spaced   out  ") == 2 && look::WordCount(L"") == 1 &&
              look::WordCount(L"\u4ECA\u65E5\u306F\u3044\u3044\u5929\u6C17\u3067\u3059\u306D") >= 3,
          "lyrics: words are counted, in scripts without spaces too");
    float lift = 0.0f;
    for (int i = 0; i < 40; ++i)
        for (float t = 0.0f; t < 3.0f; t += 0.1f) lift = std::max(lift, std::fabs(look::Lift(t, i, 1.0f)));
    Check(lift > 0.05f && lift <= 0.121f, "lyrics: the wave lifts the glyphs by a fraction of the line");

    look::Spark sparks[look::kMaxSparks];
    Check(look::Sparks(sparks, 0, 3200, 20) == 0 && look::Sparks(sparks, -5, 3200, 20) == 0 && look::Sparks(sparks, 9000, 3200, 20) == 0,
          "lyrics: no sparks before a line, none long after it");
    int most = 0;
    bool within = true;
    for (int age = 1; age < 8000; age += 37) {
        const int count = look::Sparks(sparks, age, 3200, 20);
        most = std::max(most, count);
        within = within && count >= 0 && count <= look::kMaxSparks;
        for (int i = 0; i < count; ++i)
            within = within && sparks[i].at >= 0.0f && sparks[i].at <= 1.0f && sparks[i].alpha >= 0.0f && sparks[i].alpha <= 1.0f &&
                     sparks[i].size >= 0.0f && sparks[i].size <= 1.0f;
    }
    Check(within && most >= 3, "lyrics: sparks are thrown while singing, within bounds");

    Check(look::RightToLeft(L"\u05E9\u05DC\u05D5\u05DD") && look::RightToLeft(L"123 \u0645\u0631\u062D\u0628\u0627") && !look::RightToLeft(L"Hello \u05E9") &&
              !look::RightToLeft(L"") && !look::RightToLeft(L"\u3053\u3093\u306B\u3061\u306F"),
          "lyrics: the first letter with a direction gives the reading direction");
    Check(look::CanSplit(L"Hello, world \u266A") && look::CanSplit(L"\u3053\u3093\u306B\u3061\u306F") && look::CanSplit(L"\u00C7a va?") &&
              !look::CanSplit(L"") && !look::CanSplit(L"\u0645\u0631\u062D\u0628\u0627") && !look::CanSplit(L"\u0E2A\u0E27\u0E31\u0E2A\u0E14\u0E35") &&
              !look::CanSplit(L"\u0928\u092E\u0938\u094D\u0924\u0947") && !look::CanSplit(L"a\U0001F600"),
          "lyrics: only scripts whose letters stay apart are animated letter by letter");
}

// ---------------------------------------------------------------- Frame governor (pure logic)
struct Run {
    int frames = 0;
    double ms = 0.0;
};

// One frame per cadence interval, at the cost `heavy` has on this machine at the governor's level (each level costs
// kLevelGain times the one above), until `done` or `limitMs` of frame time.
template <typename Done>
Run Drive(FrameGovernor& governor, double heavy, double limitMs, Done done) {
    Run run;
    while (run.ms < limitMs && !done(governor)) {
        governor.Record(heavy * std::pow(FrameGovernor::kLevelGain, governor.level()));
        run.ms += governor.intervalMs();
        ++run.frames;
    }
    return run;
}

void GovernorLogic() {
    const auto never = [](const FrameGovernor&) { return false; };
    const auto lowest = [](const FrameGovernor& g) { return g.level() == kLowestVisualQuality; };
    const auto better = [](const FrameGovernor& g) { return g.level() < kLowestVisualQuality; };

    FrameGovernor cheap;
    Drive(cheap, 2.0, 60000, never);
    Check(cheap.level() == 0 && cheap.intervalMs() == cheap.base(), "governor: cheap frames keep the full quality and cadence");

    FrameGovernor spiky;
    Drive(spiky, 2.0, 2000, never);
    spiky.Record(2.0 * spiky.budget());
    Drive(spiky, 2.0, 2000, never);
    Check(spiky.level() == 0, "governor: one slow frame does not lower the quality");

    FrameGovernor loaded;
    const double heavy = 4.0 * loaded.budget();
    const Run drop = Drive(loaded, heavy, 10000, lowest);
    Expect(loaded.level() == kLowestVisualQuality && drop.ms < 1500.0, "governor: sustained overload reaches the lowest quality quickly",
           "level %d after %.0f ms", loaded.level(), drop.ms);
    Expect(loaded.intervalMs() > loaded.base() && loaded.intervalMs() <= loaded.base() * FrameGovernor::kMaxStretch,
           "governor: the cadence stretches at the lowest quality, within its limit", "%.1f ms for a base of %.1f", loaded.intervalMs(),
           loaded.base());
    loaded.Restart();
    Check(loaded.level() == kLowestVisualQuality && loaded.intervalMs() == loaded.base(), "governor: a restart keeps the level of the machine");

    FrameGovernor hopeless;
    Drive(hopeless, 100.0 * hopeless.budget(), 10000, never);
    Check(hopeless.intervalMs() == hopeless.base() * FrameGovernor::kMaxStretch, "governor: the stretch is bounded whatever the machine");

    FrameGovernor recovering;
    Drive(recovering, heavy, 10000, lowest);
    const double light = 0.4 * recovering.budget();
    Drive(recovering, light, 1000, better);
    Check(recovering.level() == kLowestVisualQuality, "governor: the quality does not come back within a second of cheap frames");
    Drive(recovering, light, 20000, never);
    Check(recovering.level() == 0 && recovering.intervalMs() == recovering.base(), "governor: cheap frames restore the quality");

    FrameGovernor margin;
    int changes = 0, previous = 0;
    Drive(margin, 1.3 * margin.budget(), 60000, [&](const FrameGovernor& g) {
        changes += g.level() != previous;
        previous = g.level();
        return false;
    });
    Check(changes == 1 && margin.level() == 1, "governor: a machine at the edge of the budget settles without oscillating");

    FrameGovernor relapse;
    Drive(relapse, heavy, 10000, lowest);
    const Run first = Drive(relapse, light, 20000, better);
    Drive(relapse, heavy, 10000, lowest);
    const Run second = Drive(relapse, light, 20000, better);
    Expect(second.ms > 1.5 * first.ms, "governor: a relapse lengthens the wait before the next raise", "%.0f ms, then %.0f ms", first.ms, second.ms);

    for (int level = 0; level < kLowestVisualQuality; ++level) {
        const auto now = VisualDetailOf(level), next = VisualDetailOf(level + 1);
        Check(next.count < now.count && next.curve <= now.curve && next.rows <= now.rows && (now.glow || !next.glow),
              "visual detail decreases with the level");
    }
    Check(VisualDetailOf(-5).count == VisualDetailOf(0).count && VisualDetailOf(99).count == VisualDetailOf(kLowestVisualQuality).count,
          "visual detail clamps its level");
}

// ---------------------------------------------------------------- Frames (Direct2D, over a private registry)
using Microsoft::WRL::ComPtr;
using maximus_studio::SetVisualizerStyle;
constexpr wchar_t kHostClass[] = L"MaximusAudio.VisualizerTestHost";
constexpr UINT kProbe = WM_APP + 1; // lParam: time of the post, in clock ticks
constexpr int kStyleCount = static_cast<int>(VisualizerStyle::Count);
std::vector<double> g_waits; // ms between the post of a probe and its delivery

LRESULT CALLBACK HostProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == kProbe) {
        const Clock::time_point sent{Clock::duration(static_cast<Clock::rep>(lParam))};
        g_waits.push_back(std::chrono::duration<double, std::milli>(Clock::now() - sent).count());
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void Pump(int ms) {
    const auto end = Clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
        if (left <= 0) return;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(left), QS_ALLINPUT);
    }
}

HWND MakeHost(int width, int height) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW type{sizeof(type)};
    type.lpfnWndProc = HostProc;
    type.hInstance = instance;
    type.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    type.lpszClassName = kHostClass;
    if (!RegisterClassExW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return nullptr;
    RECT frame{0, 0, width, height};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    return CreateWindowExW(0, kHostClass, L"Visualizer test", WS_OVERLAPPEDWINDOW, 40, 40, frame.right - frame.left,
                           frame.bottom - frame.top, nullptr, nullptr, instance, nullptr);
}

HWND MakePanel(HWND host) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    RECT client{};
    GetClientRect(host, &client);
    return maximus_studio::RegisterVisualizerPanel(instance)
               ? CreateWindowExW(0, maximus_studio::kVisualizerPanelClass, L"", WS_CHILD | WS_VISIBLE, 0, 0, client.right, client.bottom,
                                 host, nullptr, instance, nullptr)
               : nullptr;
}

struct Shot {
    UINT width = 0, height = 0;
    std::vector<uint32_t> pixels; // 0x00RRGGBB, top row first
};

bool Capture(HWND window, Shot& shot) {
    RECT client{};
    GetClientRect(window, &client);
    shot.width = static_cast<UINT>(client.right);
    shot.height = static_cast<UINT>(client.bottom);
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(info.bmiHeader), static_cast<LONG>(shot.width), -static_cast<LONG>(shot.height), 1, 32, BI_RGB};
    void* bits = nullptr;
    const HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap) {
        shot = {};
        return false;
    }
    const HDC dc = CreateCompatibleDC(nullptr);
    const HGDIOBJ previous = SelectObject(dc, bitmap);
    DwmFlush();
    const BOOL printed = PrintWindow(window, dc, PW_CLIENTONLY | PW_RENDERFULLCONTENT);
    GdiFlush();
    SelectObject(dc, previous);
    DeleteDC(dc);
    if (printed) {
        const auto* first = static_cast<const uint32_t*>(bits);
        shot.pixels.assign(first, first + size_t{shot.width} * shot.height);
    } else shot = {};
    DeleteObject(bitmap);
    return printed != FALSE;
}

bool SavePng(Shot& shot, const std::filesystem::path& file) {
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmap> image;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> options;
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
           SUCCEEDED(factory->CreateBitmapFromMemory(shot.width, shot.height, GUID_WICPixelFormat32bppBGR, shot.width * 4,
                                                     shot.width * 4 * shot.height, reinterpret_cast<BYTE*>(shot.pixels.data()), &image)) &&
           SUCCEEDED(factory->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
           SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
           SUCCEEDED(encoder->CreateNewFrame(&frame, &options)) && SUCCEEDED(frame->Initialize(options.Get())) &&
           SUCCEEDED(frame->SetSize(shot.width, shot.height)) && SUCCEEDED(frame->SetPixelFormat(&format)) &&
           SUCCEEDED(frame->WriteSource(image.Get(), nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

bool SavePng(HWND window, const std::filesystem::path& file) {
    Shot shot;
    return Capture(window, shot) && SavePng(shot, file);
}

SIZE_T PrivateBytes() {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
    return counters.PrivateUsage;
}

// Every style in turn on a studio-sized panel: it draws, within a frame budget that the governor can meet by lowering the
// quality, and it releases what it allocates.
void StyleFrames(HWND host, const std::filesystem::path& shots) {
    const double budget = FrameGovernor().budget();
    const auto visit = [&](int ms, bool report) {
        for (int i = 0; i < kStyleCount; ++i) {
            const auto style = static_cast<VisualizerStyle>(i);
            SetVisualizerStyle(style);
            const auto before = VisualizerStatistics();
            Pump(ms);
            const auto after = VisualizerStatistics();
            if (!report) continue;
            const unsigned long long frames = after.frames - before.frames;
            const double full = after.frameCostMs / std::pow(FrameGovernor::kLevelGain, after.quality);
            const std::wstring label = maximus_studio::VisualizerStyleLabel(style);
            std::printf("  %-14ls %3llu frames, %5.2f ms per frame at quality %d (%5.2f ms at full quality; budget %.1f ms)\n",
                        label.c_str(), frames, after.frameCostMs, after.quality, full, budget);
            std::string name = std::to_string(i) + " ";
            for (const wchar_t c : label) name += static_cast<char>(c);
            Expect(frames >= 3, name.c_str(), "only %llu frames in %d ms", frames, ms);
            Expect(full <= 2.0 * budget, name.c_str(), "%.2f ms per frame at full quality, budget %.1f ms", full, budget);
            if (!shots.empty()) {
                std::wstring file = std::to_wstring(i) + L"-" + label + L".png";
                std::replace(file.begin(), file.end(), L' ', L'-');
                if (!SavePng(host, shots / file)) Check(false, "a screenshot could not be written");
            }
        }
    };
    visit(shots.empty() ? 500 : 2200, true);
    const SIZE_T before = PrivateBytes();
    visit(250, false);
    const SIZE_T grown = PrivateBytes() > before ? PrivateBytes() - before : 0;
    Expect(grown < 48u * 1024 * 1024, "every style: memory does not keep growing", "%.1f MB more after a second round",
           static_cast<double>(grown) / (1024.0 * 1024.0));
}

// Pumps until another current line has been drawn, that is until a frame of the panel with the lyrics on.
bool PumpUntilDrawn(int timeoutMs) {
    const auto first = maximus_studio::lyricspaint::Statistics().lines;
    const auto end = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < end) {
        Pump(10);
        if (maximus_studio::lyricspaint::Statistics().lines > first) return true;
    }
    return false;
}

// Sample age follows uptime, not WM_PAINT. PrintWindow can still see the old
// frame after EndDraw, so check the actual composed image within the interval.
template<class Ready>
bool PumpToLineAge(int from, int to, Ready ready) {
    const auto end = Clock::now() + std::chrono::milliseconds(4500);
    auto drawn = maximus_studio::lyricspaint::Statistics().lines;
    while (Clock::now() < end) {
        Pump(5);
        const auto current = maximus_studio::lyricspaint::Statistics().lines;
        if (current == drawn) continue;
        drawn = current;
        maximus_studio::karaoke::CaptionView caption;
        if (maximus_studio::karaoke::Caption(caption, true) && caption.ageMs >= from && caption.ageMs <= to && ready()) return true;
    }
    return false;
}

bool Near(uint32_t a, uint32_t b, int tolerance) {
    for (const int shift : {16, 8, 0})
        if (std::abs(static_cast<int>((a >> shift) & 0xFF) - static_cast<int>((b >> shift) & 0xFF)) > tolerance) return false;
    return true;
}

// Pixels of the lower half of the image that are, give or take a few levels, `first` or `second`: the letters of the lyrics.
int Letters(const Shot& shot, uint32_t first, uint32_t second) {
    int count = 0;
    for (UINT y = shot.height / 2; y < shot.height; ++y)
        for (UINT x = 0; x < shot.width; ++x) {
            const uint32_t pixel = shot.pixels[size_t{y} * shot.width + x] & 0xFFFFFF;
            if (Near(pixel, first, 6) || Near(pixel, second, 6)) ++count;
        }
    return count;
}

std::wstring Slug(const wchar_t* text) {
    std::wstring slug = text;
    std::replace(slug.begin(), slug.end(), L' ', L'-');
    return slug;
}

// The lyrics over the visualizer, on the sample lines of the Karaoke page: every theme with every animation draws within a
// bounded cache of layouts and the frame budget, the letters take the colors of the theme, and the choices are stored.
void LyricsFrames(HWND host, HWND panel, const std::filesystem::path& shots) {
    namespace karaoke = maximus_studio::karaoke;
    namespace look = maximus_studio::lyricslook;
    namespace paint = maximus_studio::lyricspaint;
    using maximus_studio::SetVisualizerLyricsPreview;
    const double budget = FrameGovernor().budget();

    Check(karaoke::LyricsTheme() == look::kDefaultTheme && karaoke::LyricsMotion() == look::kDefaultMotion && karaoke::LyricsHighlight(),
          "lyrics: the defaults of a new installation");
    karaoke::SetLyricsTheme(static_cast<look::Theme>(99));
    karaoke::SetLyricsMotion(static_cast<look::Motion>(-3));
    Check(karaoke::LyricsTheme() == look::kDefaultTheme && karaoke::LyricsMotion() == look::kDefaultMotion,
          "lyrics: an unknown theme or animation is refused");

    SetVisualizerStyle(VisualizerStyle::Spectrum);
    SetVisualizerLyricsPreview(panel, false);
    Pump(150);
    const auto idle = paint::Statistics().lines;
    Pump(200);
    Check(paint::Statistics().lines == idle, "lyrics: nothing is drawn without lyrics or a preview");
    SetVisualizerLyricsPreview(panel, true);
    Check(PumpUntilDrawn(1500), "lyrics: the preview draws the sample lines");

    std::vector<double> costs;
    size_t cached = 0;
    int drawn = 0, combinations = 0;
    for (int t = 0; t < look::kThemeCount; ++t)
        for (int m = 0; m < look::kMotionCount; ++m) {
            karaoke::SetLyricsTheme(static_cast<look::Theme>(t));
            karaoke::SetLyricsMotion(static_cast<look::Motion>(m));
            ++combinations;
            if (PumpUntilDrawn(1500)) ++drawn;
            const auto stats = VisualizerStatistics();
            costs.push_back(stats.frameCostMs / std::pow(FrameGovernor::kLevelGain, stats.quality));
            cached = std::max(cached, paint::Statistics().cached);
        }
    Expect(drawn == combinations, "lyrics: every theme with every animation draws", "%d of %d combinations drew a line", drawn, combinations);
    Expect(cached > 0 && cached <= paint::kMaxCachedLayouts, "lyrics: the cache of layouts is bounded", "%zu layouts", cached);
    const double typical = Percentile(costs, 0.9);
    std::printf("  lyrics: %d combinations, 90%% of the frames within %.2f ms at full quality (budget %.1f ms), up to %zu layouts cached\n",
                combinations, typical, budget, cached);
    Expect(typical <= 2.0 * budget, "lyrics: a frame with the lyrics stays within the budget", "%.2f ms, budget %.1f ms", typical, budget);

    karaoke::SetLyricsMotion(look::Motion::None);
    karaoke::SetLyricsHighlight(true);
    for (int t = 0; t < look::kThemeCount; ++t) {
        const auto theme = static_cast<look::Theme>(t);
        const look::Look& l = look::LookOf(theme);
        karaoke::SetLyricsTheme(theme);
        SetVisualizerLyricsPreview(panel, false);
        Pump(80);
        Shot bare, shown;
        const bool first = Capture(host, bare);
        SetVisualizerLyricsPreview(panel, true);
        const int without = Letters(bare, l.text, l.sung);
        int with = 0;
        const bool second = PumpToLineAge(900, 1500, [&] {
            if (!Capture(host, shown)) return false;
            with = Letters(shown, l.text, l.sung);
            return with >= without + 80;
        });
        const std::string name = "lyrics: the letters of theme " + std::to_string(t) + " take its colors";
        Expect(first && second, name.c_str(), "%d pixels of its colors, %d without the lyrics", with, without);
        if (!shots.empty() && second) {
            const std::wstring file = L"lyrics-" + Slug(maximus_studio::Tr(l.name)) + L".png";
            if (!SavePng(shown, shots / file)) Check(false, "a screenshot could not be written");
        }
    }

    // The sung part takes its color only with the highlight on.
    karaoke::SetLyricsTheme(look::Theme::Classic);
    const look::Look& classic = look::LookOf(look::Theme::Classic);
    int sung[2] = {0, 0};
    for (int highlight = 0; highlight < 2; ++highlight) {
        karaoke::SetLyricsHighlight(highlight != 0);
        Shot shot;
        Check(PumpToLineAge(1100, 1500, [&] {
            if (!Capture(host, shot) || Letters(shot, classic.text, classic.text) < 80) return false;
            sung[highlight] = Letters(shot, classic.sung, classic.sung);
            return !highlight || sung[1] >= sung[0] + 40;
        }), "lyrics: capture the highlight frame");
    }
    Expect(sung[1] >= sung[0] + 40, "lyrics: the highlight colors the sung part", "%d pixels with it, %d without", sung[1], sung[0]);
    karaoke::SetLyricsHighlight(true);

    if (!shots.empty()) {
        karaoke::SetLyricsTheme(look::Theme::Neon);
        for (int m = 0; m < look::kMotionCount; ++m) {
            const auto motion = static_cast<look::Motion>(m);
            karaoke::SetLyricsMotion(motion);
            const bool entering = motion == look::Motion::Fade || motion == look::Motion::Slide || motion == look::Motion::Zoom;
            for (const bool enter : {false, true}) {
                if (enter && !entering) continue;
                Check(PumpToLineAge(enter ? 90 : 1000, enter ? 190 : 1500, [] { return true; }), "lyrics: motion frame");
                const std::wstring file = L"lyrics-motion-" + Slug(maximus_studio::Tr(look::MotionName(motion))) + (enter ? L"-entering" : L"") + L".png";
                if (!SavePng(host, shots / file)) Check(false, "a screenshot could not be written");
            }
        }
    }

    const auto stored = [](const wchar_t* name) {
        DWORD value = 0, size = sizeof(value);
        return RegGetValueW(HKEY_CURRENT_USER, L"Software\\MaximusAudio\\Karaoke", name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS
                   ? static_cast<int>(value)
                   : -1;
    };
    karaoke::SetLyricsTheme(look::Theme::Ocean);
    karaoke::SetLyricsMotion(look::Motion::Ball);
    karaoke::SetLyricsHighlight(false);
    Check(stored(L"LyricsTheme") == static_cast<int>(look::Theme::Ocean) && stored(L"LyricsMotion") == static_cast<int>(look::Motion::Ball) &&
              stored(L"LyricsHighlight") == 0 && karaoke::LyricsTheme() == look::Theme::Ocean && karaoke::LyricsMotion() == look::Motion::Ball &&
              !karaoke::LyricsHighlight(),
          "lyrics: the choices are stored");
    karaoke::SetLyricsTheme(look::kDefaultTheme);
    karaoke::SetLyricsMotion(look::kDefaultMotion);
    karaoke::SetLyricsHighlight(true);
    SetVisualizerLyricsPreview(panel, false);
}

// The frame clock stops when nothing is visible, watches while minimized, and a frame never holds the thread up for long.
void ClockBehavior(HWND host) {
    SetVisualizerStyle(VisualizerStyle::Disco);
    ShowWindow(host, SW_HIDE);
    Pump(300);
    const auto hidden = VisualizerStatistics();
    Pump(400);
    auto now = VisualizerStatistics();
    Check(!now.clockRunning && !now.watching, "clock: a hidden panel stops the frame clock");
    Check(now.ticks == hidden.ticks && now.frames == hidden.frames, "clock: nothing is drawn while the panel is hidden");
    Check(!now.capturing, "clock: a hidden panel releases the sound capture");

    ShowWindow(host, SW_SHOWNOACTIVATE);
    Pump(400);
    now = VisualizerStatistics();
    Check(now.clockRunning && now.frames > hidden.frames, "clock: showing the panel again restarts the frames");

    ShowWindow(host, SW_MINIMIZE);
    Pump(600);
    const auto minimized = VisualizerStatistics();
    Pump(400);
    now = VisualizerStatistics();
    Check(now.watching && !now.clockRunning, "clock: a minimized panel is only watched");
    Check(now.frames == minimized.frames, "clock: nothing is drawn while the panel is minimized");

    ShowWindow(host, SW_RESTORE);
    Pump(900);
    now = VisualizerStatistics();
    Check(now.clockRunning && now.frames > minimized.frames, "clock: restoring the window restarts the frames");

    g_waits.clear();
    std::thread poster([host] {
        for (int i = 0; i < 60; ++i) {
            PostMessageW(host, kProbe, 0, static_cast<LPARAM>(Clock::now().time_since_epoch().count()));
            std::this_thread::sleep_for(std::chrono::milliseconds(17));
        }
    });
    Pump(1300);
    poster.join();
    const double slow = Percentile(g_waits, 0.9);
    Expect(g_waits.size() >= 30 && slow < 50.0, "clock: messages are served between the frames",
           "%zu probes, 90%% served within %.1f ms", g_waits.size(), slow);
}

void WithVideoPanel(void (*test)(HWND)) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const HWND host = MakeHost(480, 270);
    if (!host || !video::Register(instance)) return Check(false, "video panel: the test window cannot be created");
    RECT client{};
    GetClientRect(host, &client);
    const HWND panel = CreateWindowExW(0, video::kPanelClass, L"Nothing playing", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, client.right,
                                       client.bottom, host, nullptr, instance, nullptr);
    if (panel) {
        ShowWindow(host, SW_SHOWNOACTIVATE);
        test(panel);
    } else Check(false, "video panel: the panel cannot be created");
    DestroyWindow(host);
}

void QueryCursor(HWND window) {
    SendMessageW(window, WM_SETCURSOR, reinterpret_cast<WPARAM>(window), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}

void FullScreenPlayback(HWND panel) {
    video::ShowPicture(panel);
    const HWND surface = video::Surface(panel);
    if (!video::SetFullScreen(panel, true)) return Check(false, "video: cannot enter full screen");
    QueryCursor(surface);
    Check(!GetCursor(), "video: the child surface keeps the stationary pointer hidden");
    SendMessageW(video::Window(panel), WM_KEYDOWN, VK_ESCAPE, 0);
    Check(!video::Window(panel) && GetParent(surface) == panel && GetCursor(), "video: Escape restores the panel and pointer");

    if (!video::Detach(panel)) return Check(false, "video: cannot detach the picture");
    const HWND window = video::Window(panel);
    SendMessageW(window, WM_KEYDOWN, VK_F11, 0);
    QueryCursor(surface);
    Check(video::FullScreen(panel) && !GetCursor(), "video: F11 hides the pointer");
    SendMessageW(window, WM_KEYDOWN, VK_F11, 0);
    Check(!video::FullScreen(panel) && video::Window(panel) == window && GetCursor(), "video: F11 restores the window and pointer");
    video::Attach(panel);
}

bool FullScreenWindows() {
    WithVideoPanel(FullScreenPlayback);
    maximus_studio::ShowVisualizerFullScreen(GetModuleHandleW(nullptr));
    const HWND window = GetActiveWindow();
    if (!window) return false;
    QueryCursor(window);
    Check(!GetCursor(), "visualizer: the pointer starts hidden");
    // Simulate movement without moving the desktop pointer.
    POINT desktop{}, point{};
    GetCursorPos(&desktop);
    point = desktop;
    ScreenToClient(window, &point);
    SendMessageW(window, WM_MOUSEMOVE, 0, MAKELPARAM(point.x + 1, point.y));
    Check(GetCursor() != nullptr, "visualizer: a one-pixel move reveals the pointer");
    QueryCursor(window);
    Pump(1800);
    Check(IsWindow(window) && GetCursor(), "visualizer: the pointer remains visible during the idle delay");
    Pump(350);
    QueryCursor(window);
    // Anyone moving the real mouse during the delay rightly shows the pointer again: the idle check would be meaningless.
    POINT now{};
    GetCursorPos(&now);
    if (now.x != desktop.x || now.y != desktop.y)
        std::printf("visualizer: the desktop pointer moved during the idle delay; the hide check is skipped\n");
    else Check(IsWindow(window) && !GetCursor(), "visualizer: the pointer hides again without leaving full screen");
    SendMessageW(window, WM_KEYDOWN, VK_ESCAPE, 0);
    Pump(50);
    Check(!IsWindow(window) && GetCursor(), "visualizer: a key closes full screen and restores the pointer");
    maximus_studio::CloseVisualizer();
    return true;
}

// Radio and audio files have no picture: the visualizer stands in for the video, and a picture takes its place back.
void VideoPanelMode(HWND panel) {
    Pump(150);
    Check(!video::Visual(panel) && !video::Picture(panel), "video panel: an idle panel shows neither the visualizer nor a picture");
    const int views = VisualizerStatistics().views;

    video::ShowVisual(panel, L"Radio test");
    Pump(300);
    const auto shown = VisualizerStatistics();
    Check(video::Visual(panel) && !video::Picture(panel), "video panel: media without a picture shows the visualizer");
    Check(shown.views == views + 1, "video panel: the visualizer is a view of the clock");
    Pump(300);
    Check(VisualizerStatistics().frames > shown.frames, "video panel: the stand-in draws frames");

    video::ShowPicture(panel);
    Pump(100);
    Check(video::Picture(panel) && !video::Visual(panel), "video panel: a picture takes the visualizer's place");
    Check(VisualizerStatistics().views == views, "video panel: the stand-in is released when a picture comes");

    video::ShowVisual(panel, L"Radio test");
    video::ShowText(panel, L"Stopped");
    Check(!video::Visual(panel) && !video::Picture(panel), "video panel: the text of an idle panel replaces the visualizer");
}

bool Frames(const std::filesystem::path& shots) {
    maximus_studio::SetUiLanguage(L"en");
    if (!shots.empty()) std::filesystem::create_directories(shots);
    const HWND host = MakeHost(640, 360);
    const HWND panel = host ? MakePanel(host) : nullptr;
    if (!panel) {
        Check(false, "frames: the host window or the visualizer panel cannot be created");
        return true;
    }
    ShowWindow(host, SW_SHOWNOACTIVATE);
    Pump(500);
    g_rendering = VisualizerStatistics().frames > 0;
    if (g_rendering) {
        const auto stats = VisualizerStatistics();
        std::printf("Frames: %s rendering, %.0f ms cadence\n", stats.software ? "software" : "hardware", stats.intervalMs);
        StyleFrames(host, shots);
        LyricsFrames(host, panel, shots);
        ClockBehavior(host);
    } else {
        std::printf("Frames: no frame could be drawn here (no usable Direct2D target): the frame checks are skipped\n");
    }
    DestroyWindow(host);
    WithVideoPanel(VideoPanelMode);
    maximus_studio::CloseVisualizer();
    return true;
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring(argv[1]) == L"--fullscreen") {
        if (!RunIsolated(FullScreenWindows)) Check(false, "the isolated full-screen windows could not start");
        return g_failures ? 1 : 0;
    }
    std::filesystem::path shots;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::wstring(argv[i]) == L"--shots") shots = argv[i + 1];
    GovernorLogic();
    ColorThemes();
    LyricsLooks();
    if (!RunIsolated([&] { return Frames(shots); })) Check(false, "the isolated run could not start");
    if (!g_failures) std::printf("[OK Visualizer]\n");
    return g_failures ? 1 : 0;
}
