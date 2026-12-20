#pragma once
// Engine stage for the global parametric equalizer (room and speaker correction, set by the Auto EQ page). It runs on
// every channel pair after the graphic equalizer and before the limiter. update() is called once per block on the
// audio thread: all filter storage lives inside the objects, so nothing is allocated while processing.
#include "ParametricEqSettings.h"
#include "UserEqualizer.h"

namespace maximus_dsp {

// The filters of one strip (a left and a right chain), then the preamp. A stage that is off holds no filter and a unit gain.
struct ParametricEqBank {
    Biquad channel[2][MAXIMUS_PEQ_MAX_FILTERS];
    int count = 0;
    double gain = 1.0;

    void configure(double fs, const MaximusParametricEq& eq) noexcept {
        // Also clears the filter states: a bank is only configured while it is not the audible one.
        *this = {};
        if (maximus_peq::is_off(eq)) return;
        gain = maximus_peq::preamp_gain(eq);
        for (int i = 0; i < eq.count; ++i) {
            if (maximus_peq::is_identity(eq.filter[i])) continue;
            // The right chain copies the left one: both channels use the same coefficients, with separate states.
            const maximus_peq::Coefficients c = maximus_peq::design(eq.filter[i], fs);
            Biquad& b = channel[0][count];
            b.b0 = c.b0;
            b.b1 = c.b1;
            b.b2 = c.b2;
            b.a1 = c.a1;
            b.a2 = c.a2;
            channel[1][count] = b;
            ++count;
        }
    }

    // Filters in series, then the preamp that offsets their boosts. The gain is skipped when it is exactly 1.
    void process(double& l, double& r) noexcept {
        for (int i = 0; i < count; ++i) {
            l = channel[0][i].process(l);
            r = channel[1][i].process(r);
        }
        if (gain != 1.0) {
            l *= gain;
            r *= gain;
        }
    }

    void reset() noexcept {
        for (auto& side : channel)
            for (auto& filter : side) filter.reset();
    }
};

// Crossfade (10 ms) between two settings, including to and from the exact bypass; same scheme as UserEq.
struct ParametricEq {
    ParametricEqBank banks[2];
    int current = 0;
    MaximusParametricEq target = maximus_peq::off;
    uint32_t remaining = 0;
    double step = 0.0;

    // Applies a new setting by designing it in the idle bank, then fading over to it. A setting that arrives while a
    // fade is running is ignored and picked up by a later call, since the target still differs from it.
    // An off to off change only records the target, with no fade.
    void update(const MaximusParametricEq& setting, double fs) noexcept {
        if (remaining || maximus_eq::words(setting) == maximus_eq::words(target)) return;
        const bool idle = maximus_peq::is_off(target);
        target = setting;
        if (idle && maximus_peq::is_off(setting)) return;
        banks[1 - current].configure(fs, setting);
        remaining = std::max(1u, static_cast<uint32_t>(0.010 * fs));
        step = 1.0 / remaining;
    }

    // Follower strip (multichannel): takes over the setting and the crossfade that `lead` just started, without
    // designing the filters again. The states of the incoming bank restart from zero.
    void follow(const ParametricEq& lead) noexcept {
        if (remaining || maximus_eq::words(lead.target) == maximus_eq::words(target)) return;
        target = lead.target;
        remaining = lead.remaining;
        step = lead.step;
        auto& next = banks[remaining ? 1 - current : current];
        next = lead.banks[remaining ? 1 - lead.current : lead.current];
        next.reset();
    }

    // Runs the audible bank alone in steady state; during a fade both banks run and their outputs are mixed linearly.
    void process(double& l, double& r) noexcept {
        if (!remaining) {
            banks[current].process(l, r);
            return;
        }
        double nl = l, nr = r;
        banks[current].process(l, r);
        banks[1 - current].process(nl, nr);
        const double mix = 1.0 - --remaining * step;
        l += mix * (nl - l);
        r += mix * (nr - r);
        if (!remaining) current = 1 - current;
    }
};

}
