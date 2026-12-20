#pragma once
// Adaptive frame budget of the visualizer (Visualizer.cpp). FrameGovernor watches how long the frames cost on the
// UI thread and lowers or raises a quality level (VisualDetailOf) so that drawing never starves the rest of the
// studio. Header only, UI thread only; VisualizerStatistics is a read-only snapshot for tests and diagnostics.
#include <algorithm>
#include <cmath>

namespace maximus_studio {

// Highest level number, the cheapest quality. Levels run from 0 (full effect) to this value.
inline constexpr int kLowestVisualQuality = 3;

// What a visualizer scene may spend at a quality level; level 0 is the full effect.
struct VisualDetail {
    float count;  // share of the particle caps
    int curve;    // points of a drawn waveform (a full waveform has 512)
    int rows;     // history rows of the waterfall
    bool glow;    // soft wide strokes, halos and radial lights
};

// Lookup of the detail table; an out-of-range level is clamped to the first or last row.
constexpr VisualDetail VisualDetailOf(int level) {
    constexpr VisualDetail table[kLowestVisualQuality + 1] = {
        {1.0f, 512, 128, true}, {0.7f, 256, 96, true}, {0.45f, 170, 64, false}, {0.25f, 128, 40, false}};
    return table[level < 0 ? 0 : level > kLowestVisualQuality ? kLowestVisualQuality : level];
}

// Keeps what the visualizer costs the UI thread under a share of the frame interval. Quality drops within a few
// frames when they are too expensive and comes back slowly when they are cheap, with a longer wait after each relapse.
// At the lowest quality the cadence stretches instead, so that the duty stays bounded whatever the machine.
class FrameGovernor {
public:
    static constexpr double kSmoothing = 0.3;     // weight of the latest frame in the smoothed cost
    static constexpr double kLevelGain = 0.7;     // cost of a level relative to the one below
    static constexpr double kCalmShare = 0.55;    // smoothed cost under this share of the budget allows a better level
    static constexpr double kCalmMs = 2500.0;     // time the cost must stay low before the quality is raised
    static constexpr double kRelapseMs = 10000.0; // a drop this soon after a raise doubles the wait
    static constexpr double kMaxWaitMs = 40000.0;
    static constexpr double kForgetMs = 60000.0;  // without any change for this long the wait starts over
    static constexpr double kMaxStretch = 4.0;
    static constexpr int kSettleFrames = 3;       // frames measured at a new level before it can change again
    static constexpr int kWarmupFrames = 3;       // first frames after a start: surfaces and caches are built

    explicit FrameGovernor(double baseMs = 31.0, double duty = 0.35) : base_(baseMs), duty_(duty) {}

    // Cadence wanted at full quality (a different one for full screen); the budget follows it.
    void SetBase(double ms) { base_ = ms; }
    double base() const { return base_; }
    double budget() const { return base_ * duty_; }
    int level() const { return level_; }
    double cost() const { return cost_; }
    double intervalMs() const { return base_ * stretch_; }

    // Forgets the measurements, not the level: the machine has not changed. For when the views come back after a pause.
    void Restart() {
        seen_ = false;
        calm_ = 0.0;
        settle_ = 0;
        warmup_ = kWarmupFrames;
        stretch_ = 1.0;
    }

    // Called once per frame interval with the measured cost. The cost is smoothed, then compared with the budget
    // (base interval times duty): too expensive lowers the quality at once, cheap for long enough raises it by one level.
    // A level change rescales the smoothed cost by kLevelGain so that the new level is judged from a fair estimate.
    // UI-thread cost in milliseconds of the frames drawn during one interval.
    void Record(double costMs) {
        if (warmup_ > 0) {
            --warmup_;
            return;
        }
        const double limit = budget(), elapsed = intervalMs();
        clock_ += elapsed;
        if (clock_ - changed_ > kForgetMs) wait_ = kCalmMs;
        cost_ = seen_ ? cost_ + (costMs - cost_) * kSmoothing : costMs;
        seen_ = true;
        calm_ = cost_ < limit * kCalmShare ? calm_ + elapsed : 0.0;
        if (settle_ > 0) --settle_;
        if (cost_ > limit && level_ < kLowestVisualQuality && settle_ == 0) {
            ++level_;
            cost_ *= kLevelGain;
            settle_ = kSettleFrames;
            calm_ = 0.0;
            if (clock_ - raised_ < kRelapseMs) wait_ = std::min(wait_ * 2.0, kMaxWaitMs);
            changed_ = clock_;
        } else if (calm_ >= wait_ && level_ > 0) {
            --level_;
            cost_ /= kLevelGain;
            calm_ = 0.0;
            raised_ = changed_ = clock_;
        }
        stretch_ = level_ == kLowestVisualQuality ? std::clamp(cost_ / limit, 1.0, kMaxStretch) : 1.0;
    }

private:
    // clock_ is the simulated time (sum of the intervals), changed_ and raised_ are stamps on that clock; wait_ is how
    // long the cost must stay calm before the next raise. stretch_ is the cadence multiplier used at the lowest level.
    double base_, duty_;
    int level_ = 0;
    double cost_ = 0.0, stretch_ = 1.0, calm_ = 0.0, wait_ = kCalmMs;
    double clock_ = 0.0, changed_ = 0.0, raised_ = -kRelapseMs;
    int settle_ = 0, warmup_ = kWarmupFrames;
    bool seen_ = false;
};

// Counters of the visualizer clock, for tests and diagnostics.
struct VisualizerStats {
    int views = 0;               // live windows drawing the visualizer (panels, preview, full screen, floating)
    int active = 0;              // of those, the ones shown and not minimized
    bool clockRunning = false;   // frame timer armed at the cadence of the frames
    bool watching = false;       // slow timer armed: a view is minimized or on another desktop, none is shown
    bool capturing = false;      // loopback capture requested
    unsigned long long ticks = 0;
    unsigned long long frames = 0;
    int quality = 0;             // 0 (full) .. kLowestVisualQuality
    double intervalMs = 0.0;     // current cadence
    double frameCostMs = 0.0;    // smoothed UI-thread cost of the frames
    bool software = false;       // frames are rasterized on the CPU (the adapter could not present)
};

VisualizerStats VisualizerStatistics();

} // namespace maximus_studio
