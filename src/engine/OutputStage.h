#pragma once
// Engine stage for the global output options (loudness, left/right swap, mono, balance). One OutputStage serves
// one channel pair and runs after the equalizers and before the limiter. Everything is stored inside the object and
// configure() is called once per block on the audio thread, so nothing is allocated while processing.
#include "OutputOptionsSettings.h"
#include "ParametricEqSettings.h"
#include "UserEqualizer.h"

namespace maximus_dsp {

// Output options of one channel pair (see MaximusOutputOptions): loudness shelves, left/right swap, mono downmix and
// balance, in that order. The mono, swap and balance values glide over about 20 ms so that a change never clicks; the
// neutral options leave the samples untouched (exact bypass), also while they glide back to neutral.
struct OutputStage {
    // Cheap when nothing changed: the record is compared byte by byte and a repeated call returns at once.
    void configure(double fs, const MaximusOutputOptions& options) noexcept {
        if (words_equal(options, applied_)) return;
        applied_ = options;
        maximus_output::balance_gains(options.balance, target_left_, target_right_);
        target_mono_ = options.mono ? 1.0 : 0.0;
        target_swap_ = options.swap ? 1.0 : 0.0;
        if (options.loudness != shelves_for_) {
            shelves_for_ = options.loudness;
            if (options.loudness > 0) {
                // The same RBJ shelves as the parametric equalizer, so the response can be drawn from one definition.
                for (int channel = 0; channel < 2; ++channel) {
                    set(bass_[channel], maximus_peq::design(MAXIMUS_PEQ_LOW_SHELF, maximus_output::kLoudnessBassHz, 0.7071,
                                                            maximus_output::loudness_bass_db(options.loudness), fs));
                    set(treble_[channel], maximus_peq::design(MAXIMUS_PEQ_HIGH_SHELF, maximus_output::kLoudnessTrebleHz, 0.7071,
                                                              maximus_output::loudness_treble_db(options.loudness), fs));
                }
            }
        }
        // One-pole coefficient whose time constant is 20 ms: each frame moves that fraction of the way to the target.
        smoothing_ = 1.0 - std::exp(-1.0 / (0.020 * fs));
        // The shelves start from silence, not from the tail of an earlier setting.
        if (options.loudness > 0 && !shelves_) reset();
        shelves_ = options.loudness > 0;
        settling_ = true;
        refresh_active();
    }

    // Returns the pair processed in place; a no-op as long as the options are neutral.
    void process(double& left, double& right) noexcept {
        if (!active_) return;
        if (settling_) glide();
        if (shelves_) {
            left = treble_[0].process(bass_[0].process(left));
            right = treble_[1].process(bass_[1].process(right));
        }
        // swap_ and mono_ are glide positions from 0 to 1: the pair is first mixed toward the swapped channels, then
        // toward the mid signal, and the balance gains apply last.
        const double a = left + swap_ * (right - left), b = right + swap_ * (left - right);
        const double middle = 0.5 * (left + right);
        left = (a + mono_ * (middle - a)) * gain_left_;
        right = (b + mono_ * (middle - b)) * gain_right_;
    }

    void reset() noexcept {
        for (int channel = 0; channel < 2; ++channel) {
            bass_[channel].reset();
            treble_[channel].reset();
        }
    }

private:
    static bool words_equal(const MaximusOutputOptions& a, const MaximusOutputOptions& b) noexcept {
        return std::memcmp(&a, &b, sizeof(a)) == 0;
    }
    static void set(Biquad& biquad, const maximus_peq::Coefficients& c) noexcept {
        biquad.b0 = c.b0;
        biquad.b1 = c.b1;
        biquad.b2 = c.b2;
        biquad.a1 = c.a1;
        biquad.a2 = c.a2;
    }
    bool neutral_targets() const noexcept {
        return target_left_ == 1.0 && target_right_ == 1.0 && target_mono_ == 0.0 && target_swap_ == 0.0 && !shelves_;
    }
    bool at_targets() const noexcept {
        return gain_left_ == target_left_ && gain_right_ == target_right_ && mono_ == target_mono_ && swap_ == target_swap_;
    }
    // The stage is skipped only when the targets are neutral and the glide has already arrived there.
    void refresh_active() noexcept { active_ = !(neutral_targets() && at_targets()); }

    // Moves the glide positions toward their targets and snaps once close enough, so the stage can go inactive again.
    void glide() noexcept {
        const auto approach = [this](double& value, double target) {
            value += smoothing_ * (target - value);
            if (std::abs(target - value) < 1e-6) value = target;
        };
        approach(gain_left_, target_left_);
        approach(gain_right_, target_right_);
        approach(mono_, target_mono_);
        approach(swap_, target_swap_);
        if (at_targets()) {
            settling_ = false;
            refresh_active();
        }
    }

    MaximusOutputOptions applied_ = maximus_output::defaults;
    Biquad bass_[2], treble_[2];
    int shelves_for_ = 0;
    bool shelves_ = false, active_ = false, settling_ = false;
    double smoothing_ = 0.0;
    double gain_left_ = 1.0, gain_right_ = 1.0, mono_ = 0.0, swap_ = 0.0;
    double target_left_ = 1.0, target_right_ = 1.0, target_mono_ = 0.0, target_swap_ = 0.0;
};

}
