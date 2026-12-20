#pragma once
// First stage of the output chain, per channel pair: digital gain, optional tube coloration, latency, then pitch
// shifting (see the description of the class below). Every change of gain, tube or delay glides over about 10 ms
// so it never clicks. init() allocates the buffers and must run before audio starts; process() works on one frame
// at a time from the audio thread and never allocates.
#include "MaximusAudio.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

// Preamp: gain, tube (adjustable drive and bias), latency, then time-domain pitch shifting: two read heads half a
// grain apart scan the same stereo buffer; a triangular crossfade hides each head's jump back at the start of a grain.
class ToneStage {
public:
    // Sizes the pitch buffer (one 40 ms grain) and the delay line (longest delay) for the sampling rate, and returns
    // every control to neutral. Allocates: not for the audio thread.
    void init(double fs) {
        fs_ = fs;
        window_ = std::max(16.0, std::round(0.040 * fs));
        buffer_.assign(static_cast<size_t>(window_) + 4, {});
        delayLine_.assign(static_cast<size_t>(std::ceil(static_cast<int>(MAXIMUS_PREAMP_MAX_DELAY_MS) * 0.001 * fs)) + 1, {});
        delayHead_ = delay_ = nextDelay_ = targetDelay_ = 0;
        delayFade_ = 0;
        fadeFrames_ = std::max(1, static_cast<int>(0.010 * fs));
        gain_ = targetGain_ = 1.0;
        wet_ = phase_ = delta_ = 0.0;
        gainDb_ = pitch_ = gainFrames_ = 0;
        head_ = warm_ = 0;
        model_ = MAXIMUS_PREAMP_CLEAN;
        tuning_ = {};
        tubeFrames_ = 0;
        drive_ = asym_ = 0;
        tube_ = {};
        // Smoothing coefficient of the DC tracker of the tube, a one-pole with a 10 Hz corner (6.2831853 is 2 pi).
        dcStep_ = -std::expm1(-6.28318530718 * 10 / fs);
    }

    // An unknown model falls back to the clean path. A change of model fades the drive and the bias over 10 ms.
    void setModel(MaximusPreampModel model) noexcept {
        if (static_cast<unsigned>(model) >= MAXIMUS_PREAMP_COUNT) model = MAXIMUS_PREAMP_CLEAN;
        if (model == model_) return;
        model_ = model;
        retarget();
    }

    // Fine tuning of the tube (drive and bias) and the added latency, which is clamped to the delay line length.
    void tune(const MaximusPreampTuning& tuning) noexcept {
        if (tuning.drive != tuning_.drive || tuning.bias != tuning_.bias) {
            tuning_ = tuning;
            retarget();
        }
        const auto ms = std::min<unsigned>(tuning.delay_ms, MAXIMUS_PREAMP_MAX_DELAY_MS);
        // The latency added here is deliberately not reported to Windows, otherwise players would compensate for it.
        targetDelay_ = delayLine_.empty() ? 0 : std::min(static_cast<size_t>(std::lround(ms * 0.001 * fs_)), delayLine_.size() - 1);
    }

    // Digital gain in dB and pitch shift in semitones. A shift of s semitones reads the buffer at the ratio 2^(s/12):
    // delta_ is how fast the read head drifts, as a fraction of a grain per frame (positive when shifting down).
    void configure(int gainDb, int semitones) noexcept {
        if (gainDb != gainDb_) {
            gainDb_ = gainDb;
            targetGain_ = std::pow(10.0, gainDb / 20.0);
            gainStep_ = (targetGain_ - gain_) / fadeFrames_;
            gainFrames_ = fadeFrames_;
        }
        if (pitch_ != semitones) {
            pitch_ = semitones;
            if (pitch_) delta_ = (1.0 - std::exp2(semitones / 12.0)) / window_;
            else if (wet_ == 0.0) warm_ = 0;
        }
    }

    // False when the stage would leave the signal untouched, so process() can return at once; a fade in progress
    // or a pitch shifter that is still fading out keeps it active.
    bool active() const noexcept {
        return gainDb_ || gainFrames_ || pitch_ || wet_ > 0.0 || model_ || tubeFrames_ || delay_ || targetDelay_ || delayFade_;
    }

    // One stereo frame, in place. The order is fixed: gain, tube, delay, pitch.
    void process(double& left, double& right) noexcept {
        if (!active()) return;
        if (gainFrames_) {
            gain_ += gainStep_;
            if (--gainFrames_ == 0) gain_ = targetGain_;
        }
        left *= gain_;
        right *= gain_;
        if (model_ || tubeFrames_) {
            if (tubeFrames_) {
                drive_ += driveStep_; asym_ += asymStep_;
                if (!--tubeFrames_) {
                    drive_ = targetDrive_; asym_ = targetAsym_;
                    if (!model_) tube_ = {};
                }
            }
            if (drive_ > 0) { left = color(left, tube_[0]); right = color(right, tube_[1]); }
        }
        if (delay_ || targetDelay_ || delayFade_) delay(left, right);
        if (!pitch_ && wet_ == 0.0) { warm_ = 0; return; }
        buffer_[head_] = {left, right};
        if (warm_ < buffer_.size()) ++warm_;
        if (warm_ == buffer_.size()) {
            wet_ = std::clamp(wet_ + (pitch_ ? 1.0 : -1.0) / fadeFrames_, 0.0, 1.0);
            const auto a = tap(phase_);
            const auto b = tap(phase_ < 0.5 ? phase_ + 0.5 : phase_ - 0.5);
            const double w = 1.0 - std::abs(2.0 * phase_ - 1.0);
            left += wet_ * (b[0] + w * (a[0] - b[0]) - left);
            right += wet_ * (b[1] + w * (a[1] - b[1]) - right);
            phase_ += delta_;
            if (phase_ >= 1.0) phase_ -= 1.0;
            else if (phase_ < 0.0) phase_ += 1.0;
        }
        if (++head_ == buffer_.size()) head_ = 0;
        if (!pitch_ && wet_ == 0.0) warm_ = 0;
    }

private:
    struct TubeChannel { double last{}, odd{}, even{}, dc{}; };
    std::array<TubeChannel, 2> tube_{};
    MaximusPreampModel model_{MAXIMUS_PREAMP_CLEAN};
    MaximusPreampTuning tuning_{};
    int tubeFrames_{};
    double drive_{}, asym_{}, driveStep_{}, asymStep_{}, targetDrive_{}, targetAsym_{}, dcStep_{};

    void retarget() noexcept {
        // Per-model base values, indexed by MaximusPreampModel; the user tuning scales them: drive by 4^(drive/100),
        // bias by 1 + bias/100. The stage then fades to the new values over 10 ms.
        // Saturation (slope of x / sqrt(1 + d x^2)) and bias asymmetry of each tube.
        static constexpr double drives[MAXIMUS_PREAMP_COUNT] = {0, .45, 1.3, 3.2, .8, 2.2, .25, 4.5, 1.8, .6, 2.6, 3.0, .35, 1.0};
        static constexpr double biases[MAXIMUS_PREAMP_COUNT] = {0, .035, .07, .115, .05, .095, .025, .04, .12, .02, .03, .025, .015, .16};
        targetDrive_ = drives[model_] * std::pow(4.0, tuning_.drive / 100.0);
        targetAsym_ = biases[model_] * (1.0 + tuning_.bias / 100.0);
        driveStep_ = (targetDrive_ - drive_) / fadeFrames_;
        asymStep_ = (targetAsym_ - asym_) / fadeFrames_;
        tubeFrames_ = fadeFrames_;
    }

    // Stereo delay; a change crossfades between the old and the new tap. Starting from 0, the line is cleared: sound
    // resumes after the requested delay, without replaying old frames.
    void delay(double& left, double& right) noexcept {
        if (!delayFade_ && targetDelay_ != delay_) {
            if (!delay_) std::fill(delayLine_.begin(), delayLine_.end(), DelayFrame{});
            nextDelay_ = targetDelay_;
            delayFade_ = fadeFrames_;
        }
        const size_t size = delayLine_.size();
        delayLine_[delayHead_] = {static_cast<float>(left), static_cast<float>(right)};
        const auto tap = [&](size_t frames) -> const DelayFrame& {
            return delayLine_[delayHead_ >= frames ? delayHead_ - frames : delayHead_ + size - frames];
        };
        const DelayFrame& now = tap(delay_);
        left = now[0];
        right = now[1];
        if (delayFade_) {
            const double t = 1.0 - static_cast<double>(--delayFade_) / fadeFrames_;
            const DelayFrame& next = tap(nextDelay_);
            left += t * (next[0] - left);
            right += t * (next[1] - right);
            if (!delayFade_) delay_ = nextDelay_;
        }
        if (++delayHead_ == size) delayHead_ = 0;
    }
    using DelayFrame = std::array<float, 2>;
    std::vector<DelayFrame> delayLine_;
    size_t delayHead_ = 0, delay_ = 0, nextDelay_ = 0, targetDelay_ = 0;
    int delayFade_ = 0;
    double fs_ = 48000;

    // Soft saturation x / sqrt(1 + d x^2) plus an even-harmonic term scaled by the bias. The nonlinear residuals are
    // evaluated at the previous sample, the midpoint and the current sample and averaged with weights 1-2-1, which
    // approximates 2x oversampling and limits aliasing without delaying the direct signal.
    double color(double x, TubeChannel& c) noexcept {
        // Only the nonlinear branch runs at 2x; the direct path keeps its treble and its latency.
        const double mid = .5 * (x + c.last);
        const double m = mid / std::sqrt(1 + drive_ * mid * mid);
        const double y = x / std::sqrt(1 + drive_ * x * x);
        const double odd = .25 * (c.odd + 2 * (m - mid) + (y - x));
        const double even = .25 * (c.even + 2 * m*m + y*y);
        c.dc += dcStep_ * (even - c.dc);
        c.last = x; c.odd = y - x; c.even = y*y;
        return x + odd + asym_ * (even - c.dc);
    }
    using Frame = std::array<double, 2>;
    // Reads the grain buffer behind the write head, with linear interpolation. phase 0..1 is the distance travelled
    // inside the grain: the delay grows from 1 frame to one whole grain.
    Frame tap(double phase) const noexcept {
        double pos = static_cast<double>(head_) - (1.0 + phase * window_);
        if (pos < 0) pos += static_cast<double>(buffer_.size());
        if (pos >= static_cast<double>(buffer_.size())) pos = 0.0;
        const auto i = static_cast<size_t>(pos);
        const double f = pos - static_cast<double>(i);
        const auto& a = buffer_[i];
        const auto& b = buffer_[i + 1 == buffer_.size() ? 0 : i + 1];
        return {a[0] + f * (b[0] - a[0]), a[1] + f * (b[1] - a[1])};
    }
    std::vector<Frame> buffer_;
    size_t head_ = 0, warm_ = 0;
    int fadeFrames_ = 1, gainFrames_ = 0, gainDb_ = 0, pitch_ = 0;
    double window_ = 1, phase_ = 0, delta_ = 0, wet_ = 0;
    double gain_ = 1, targetGain_ = 1, gainStep_ = 0;
};
