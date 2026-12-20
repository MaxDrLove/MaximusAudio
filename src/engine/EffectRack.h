#pragma once
// Creative effects (distortion, bitcrush, phaser, flanger, chorus, tremolo, echo) and the per-channel-pair strip that
// chains every engine stage. One EffectRack processes one channel pair, in double precision, frame by frame on the
// audio thread. Only init() allocates (the delay lines); processing, configuring and resetting never do, so
// configure() can be called each block. The same rack type serves the playback and the microphone direction.
#include "MaximusAudio.h"
#include "OutputStage.h"
#include "ParametricEqualizer.h"
#include "ToneStage.h"
#include "UserEqualizer.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace maximus_dsp {

// Creative effects (MaximusEffectRack) in MaximusEffect order. Only init() allocates (delay lines, may throw
// std::bad_alloc). Effects fade in/out over 20 ms and their parameters glide over about 30 ms.
class EffectRack {
public:
    // Delay line sizes: 8 ms for the flanger, 35 ms for the chorus and 1.25 s for the echo (its longest time is 1.2 s).
    void init(double fs) {
        fs_ = fs;
        fade_ = 1.0 / std::max(1.0, 0.020 * fs);
        glide_ = 1.0 - std::exp(-1.0 / (0.030 * fs));
        damp_ = 1.0 - std::exp(-kTwoPi * 4500.0 / fs);
        for (auto& line : flanger_) line.init(0.008 * fs);
        for (auto& line : chorus_) line.init(0.035 * fs);
        for (auto& line : echo_) line.init(1.25 * fs);
        ready_ = true;
        reset();
    }

    // Reads which effects are on for this direction (input = microphone, output = playback) and their parameters.
    // An effect that is switched off keeps running until its fade-out ends, and a newly started one begins clean.
    void configure(const MaximusEffectRack& rack, bool input) noexcept {
        const unsigned mask = ready_ ? (input ? rack.input_mask : rack.output_mask) : 0u;
        for (int i = 0; i < MAXIMUS_FX_COUNT; ++i) {
            auto& s = stage_[i];
            s.on = ((mask >> i) & 1u) && rack.amount[i] > 0;
            if (!s.on) continue; // while fading out, the effect keeps its last parameters
            targets(i, rack.amount[i] * 0.01, rack.color[i] * 0.01, s.target);
            if (!((running_ >> i) & 1u)) {
                clear(i);
                s.value = s.target;
                s.wet = 0.0;
                running_ |= 1u << i;
            }
        }
    }

    // True while at least one effect is audible, fades included; when false, process() costs nothing.
    bool active() const noexcept { return running_ != 0; }

    void reset() noexcept {
        running_ = 0;
        for (int i = 0; i < MAXIMUS_FX_COUNT; ++i) {
            stage_[i].on = false;
            stage_[i].wet = 0.0;
            clear(i);
        }
    }

    // One stereo frame, in place. The running effects are applied in series in MaximusEffect order, each one blended
    // with the dry signal by its own fade (wet), and a finished fade-out stops the effect.
    void process(double& l, double& r) noexcept {
        if (!running_) return;
        for (int i = 0; i < MAXIMUS_FX_COUNT; ++i) {
            if (!((running_ >> i) & 1u)) continue;
            auto& s = stage_[i];
            s.wet = s.on ? std::min(1.0, s.wet + fade_) : s.wet - fade_;
            if (s.wet <= 0.0) {
                s.wet = 0.0;
                running_ &= ~(1u << i);
                continue;
            }
            for (int k = 0; k < 3; ++k) s.value[k] += glide_ * (s.target[k] - s.value[k]);
            double y[2] = {l, r};
            render(i, s, y);
            l += s.wet * (y[0] - l);
            r += s.wet * (y[1] - r);
        }
    }

private:
    static constexpr double kTwoPi = 6.283185307179586;

    // Mono delay line of floats with a linearly interpolated, fractional read position. A one-frame margin and a
    // few spare samples keep the interpolation inside the buffer.
    class Line {
        std::vector<float> data_;
        size_t head_ = 0;
    public:
        void init(double samples) { data_.assign(static_cast<size_t>(std::ceil(samples)) + 4, 0.0f); head_ = 0; }
        void clear() noexcept { std::fill(data_.begin(), data_.end(), 0.0f); head_ = 0; }
        void push(double x) noexcept {
            data_[head_] = static_cast<float>(x);
            if (++head_ == data_.size()) head_ = 0;
        }
        double read(double delay) const noexcept {
            const double size = static_cast<double>(data_.size());
            double pos = static_cast<double>(head_) - std::clamp(delay, 1.0, size - 2.0);
            if (pos < 0.0) pos += size;
            const auto i = static_cast<size_t>(pos);
            const auto j = i + 1 == data_.size() ? 0 : i + 1;
            return data_[i] + (pos - static_cast<double>(i)) * (data_[j] - data_[i]);
        }
    };

    // State of one effect: on = requested, wet = fade position (0..1), phase = modulation oscillator position (0..1),
    // value and target = the three parameters now and aimed at (value glides toward target).
    struct Stage {
        bool on = false;
        double wet = 0.0, phase = 0.0;
        std::array<double, 3> value{}, target{};
    };

    // Parameters derived from amount m and color c (0..1), smoothed per sample afterwards.
    // The slots depend on the effect: distortion = drive, makeup gain, tone filter coefficient; bitcrush = quantizer
    // steps, sample-hold increment, mix; modulations = depth, oscillator increment per frame; echo = depth, delay in
    // frames. The color ranges are the ones listed with MaximusEffect.
    void targets(int effect, double m, double c, std::array<double, 3>& t) const noexcept {
        switch (effect) {
        case MAXIMUS_FX_DISTORTION: {
            const double drive = std::pow(10.0, 1.5 * m); // 0 to +30 dB
            t = {drive, std::pow(drive, -0.4), 1.0 - std::exp(-kTwoPi * 1500.0 * std::pow(8.0, c) / fs_)};
            break;
        }
        case MAXIMUS_FX_BITCRUSH:
            t = {std::exp2(15.0 - 12.0 * m), std::min(1.0, 2000.0 * std::pow(12.0, c) / fs_), std::min(1.0, 2.0 * m)};
            break;
        case MAXIMUS_FX_PHASER:  t = {m, 0.05 * std::pow(100.0, c) / fs_, 0.0}; break;
        case MAXIMUS_FX_FLANGER: t = {m, 0.05 * std::pow(40.0, c) / fs_, 0.0}; break;
        case MAXIMUS_FX_CHORUS:  t = {m, 0.1 * std::pow(30.0, c) / fs_, 0.0}; break;
        case MAXIMUS_FX_TREMOLO: t = {m, 1.5 * std::pow(8.0, c) / fs_, 0.0}; break;
        default:                 t = {m, 0.060 * std::pow(20.0, c) * fs_, 0.0}; break; // echo: delay in samples
        }
    }

    // Empties the memory of one effect (delay lines, filter and hold states) so that it starts from silence.
    void clear(int effect) noexcept {
        auto& s = stage_[effect];
        s.phase = 0.25; // modulations start at their peak
        switch (effect) {
        case MAXIMUS_FX_DISTORTION: drive_ = {}; tone_ = {}; break;
        case MAXIMUS_FX_BITCRUSH:   hold_ = {}; holdPhase_ = 1.0; break;
        case MAXIMUS_FX_PHASER:     allpass_ = {}; phaserFeedback_ = {}; break;
        case MAXIMUS_FX_FLANGER:    for (auto& line : flanger_) line.clear(); break;
        case MAXIMUS_FX_CHORUS:     for (auto& line : chorus_) line.clear(); break;
        case MAXIMUS_FX_ECHO:       for (auto& line : echo_) line.clear(); echoDamp_ = {}; break;
        default: break;
        }
    }

    // Moves an oscillator phase (0..1) forward by one step and wraps it.
    static double advance(double& phase, double step) noexcept {
        phase += step;
        if (phase >= 1.0) phase -= 1.0;
        return phase;
    }
    // Smooth saturation curve that tends to plus or minus 1 without a hard corner.
    static double soft(double u) noexcept { return u / std::sqrt(1.0 + u * u); }

    // Processes one stereo frame of one effect: y holds the dry frame on entry and the fully wet frame on return;
    // the caller applies the fade.
    void render(int effect, Stage& s, double (&y)[2]) noexcept {
        const auto& v = s.value;
        switch (effect) {
        case MAXIMUS_FX_DISTORTION:
            for (int c = 0; c < 2; ++c) { // saturation also evaluated at the midpoint: less aliasing
                const double u = v[0] * y[c];
                const double sat = 0.5 * (soft(0.5 * (u + drive_[c])) + soft(u));
                drive_[c] = u;
                y[c] = tone_[c] += v[2] * (v[1] * sat - tone_[c]);
            }
            break;
        case MAXIMUS_FX_BITCRUSH:
            holdPhase_ += v[1];
            if (holdPhase_ >= 1.0) {
                holdPhase_ -= std::floor(holdPhase_);
                for (int c = 0; c < 2; ++c) hold_[c] = std::nearbyint(y[c] * v[0]) / v[0];
            }
            for (int c = 0; c < 2; ++c) y[c] += v[2] * (hold_[c] - y[c]);
            break;
        case MAXIMUS_FX_PHASER: {
            // Four all-pass stages swept between 300 Hz and 1.8 kHz (a factor 6 on a log scale), with feedback.
            const double phase = advance(s.phase, v[1]);
            for (int c = 0; c < 2; ++c) { // right channel in quadrature: stereo sweep
                const double hz = 300.0 * std::exp(1.791759469228055 * (0.5 + 0.5 * std::sin(kTwoPi * (phase + 0.25 * c))));
                const double t = std::tan(3.141592653589793 * hz / fs_), a = (t - 1.0) / (t + 1.0);
                double u = y[c] + 0.5 * v[0] * phaserFeedback_[c];
                for (auto& z : allpass_[c]) {
                    const double out = a * u + z;
                    z = u - a * out;
                    u = out;
                }
                phaserFeedback_[c] = u;
                y[c] += 0.5 * v[0] * (u - y[c]);
            }
            break;
        }
        case MAXIMUS_FX_FLANGER: {
            // Short feedback delay swept between 0.3 ms and 5 ms; the right channel runs a quarter cycle later.
            const double phase = advance(s.phase, v[1]);
            for (int c = 0; c < 2; ++c) {
                const double delay = fs_ * (0.0003 + 0.00235 * (1.0 + std::sin(kTwoPi * (phase + 0.25 * c))));
                const double d = flanger_[c].read(delay);
                flanger_[c].push(y[c] + 0.6 * v[0] * d);
                y[c] += 0.5 * v[0] * (d - y[c]);
            }
            break;
        }
        case MAXIMUS_FX_CHORUS: {
            // One detuned voice around 20 ms, modulated by 2.5 ms in opposite directions on the two channels.
            const double lfo = std::sin(kTwoPi * advance(s.phase, v[1]));
            for (int c = 0; c < 2; ++c) {
                const double voice = chorus_[c].read(fs_ * (0.020 + 0.0025 * (c ? -lfo : lfo)));
                chorus_[c].push(y[c]);
                y[c] = (y[c] + 0.7 * v[0] * voice) / (1.0 + 0.35 * v[0]);
            }
            break;
        }
        case MAXIMUS_FX_TREMOLO: {
            // Gain swings between 1 and 1 - depth; both channels share it, so the image does not move.
            const double g = 1.0 - 0.5 * v[0] * (1.0 - std::sin(kTwoPi * advance(s.phase, v[1])));
            y[0] *= g;
            y[1] *= g;
            break;
        }
        default: // echo: feedback damped at 4.5 kHz
            for (int c = 0; c < 2; ++c) {
                const double e = echo_[c].read(v[1]);
                echoDamp_[c] += damp_ * (e - echoDamp_[c]);
                echo_[c].push(y[c] + (0.15 + 0.5 * v[0]) * echoDamp_[c]);
                y[c] += 0.6 * v[0] * e;
            }
            break;
        }
    }

    double fs_ = 48000.0, fade_ = 1.0, glide_ = 1.0, damp_ = 1.0;
    bool ready_ = false;
    unsigned running_ = 0;
    std::array<Stage, MAXIMUS_FX_COUNT> stage_{};
    std::array<double, 2> drive_{}, tone_{}, hold_{}, phaserFeedback_{}, echoDamp_{};
    double holdPhase_ = 1.0;
    std::array<std::array<double, 4>, 2> allpass_{};
    std::array<Line, 2> flanger_, chorus_, echo_;
};

// Interleaved channel pair handled by one strip; right == left: single channel (left output kept).
// `symmetric`: a left/right pair of the layout (FL/FR, BL/BR...), as opposed to channels paired only to share a strip
// (center with LFE): balance, mono and swap, which are about left and right, leave the others alone.
struct ChannelPair { uint8_t left = 0, right = 0; bool symmetric = false; };

// Pairs the symmetric channels of a layout (dwChannelMask); the others (center, LFE, top centers, channels outside
// the mask) are paired in order, an odd last one stays alone. A strip never mixes its two channels.
inline uint32_t pair_channels(uint32_t channels, uint32_t mask, ChannelPair (&pairs)[MAXIMUS_MAX_CHANNELS]) noexcept {
    channels = std::min<uint32_t>(channels, MAXIMUS_MAX_CHANNELS);
    // slot[bit] is the position, in the interleaved frame, of the speaker with that dwChannelMask bit (the channels
    // follow the order of the bits), or -1 when the layout has no such speaker.
    int slot[32];
    std::fill(std::begin(slot), std::end(slot), -1);
    uint32_t next = 0;
    for (uint32_t bit = 0; bit < 32 && next < channels; ++bit)
        if (mask & (1u << bit)) slot[bit] = static_cast<int>(next++);
    // FL/FR, BL/BR, FLC/FRC, SL/SR, TFL/TFR, TBL/TBR
    constexpr int kSymmetric[][2] = {{0, 1}, {4, 5}, {6, 7}, {9, 10}, {12, 14}, {15, 17}};
    bool used[MAXIMUS_MAX_CHANNELS] = {};
    uint32_t count = 0;
    for (const auto& s : kSymmetric) {
        const int a = slot[s[0]], b = slot[s[1]];
        if (a < 0 || b < 0) continue;
        pairs[count++] = {static_cast<uint8_t>(a), static_cast<uint8_t>(b), true};
        used[a] = used[b] = true;
    }
    int pending = -1;
    for (uint32_t c = 0; c < channels; ++c) {
        if (used[c]) continue;
        if (pending < 0) {
            pending = static_cast<int>(c);
            continue;
        }
        pairs[count++] = {static_cast<uint8_t>(pending), static_cast<uint8_t>(c)};
        pending = -1;
    }
    if (pending >= 0) pairs[count++] = {static_cast<uint8_t>(pending), static_cast<uint8_t>(pending)};
    return count;
}

// The stages that process one additional channel pair of a multichannel layout, in chain order: preamp and pitch,
// effects, graphic equalizer, parametric equalizer, output options. The first pair uses the stages of the engine
// itself; every other pair gets a strip, so each pair has its own filter states while the settings are shared.
// The limiter that follows is common to all pairs and is not part of a strip.
struct ChannelStrip {
    ::ToneStage tone;
    EffectRack fx;
    UserEq eq;
    ParametricEq peq;
    OutputStage output;

    // Allocates the effect delay lines (may throw); the other stages are reset to neutral.
    void init(double fs) {
        tone.init(fs);
        fx.init(fs);
        eq = {};
        peq = {};
        output = {};
    }
};

}
