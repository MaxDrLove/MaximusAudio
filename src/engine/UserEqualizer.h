#pragma once
// Graphic equalizer of the engine (8 to 32 bands) and the filter building blocks shared by the other stages:
// the Biquad section is also used by the parametric equalizer and the output stage. Designing a curve solves a small
// linear system, but only when the user setting changes; all storage is fixed-size and lives in the objects, so the
// audio thread never allocates. The processing is done in double precision, per channel pair.
#include "EqualizerSettings.h"
#include <algorithm>
#include <cmath>
#include <numbers>

namespace maximus_dsp {

// Transposed direct form II biquad (double precision), RBJ design.
struct Biquad {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    double z1 = 0.0, z2 = 0.0;

    inline double process(double x) noexcept {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
    void reset() noexcept { z1 = 0.0; z2 = 0.0; }

    // Normalizes a raw RBJ section by a0, so the recursion only needs a1 and a2.
    void set(double nb0, double nb1, double nb2, double na0, double na1, double na2) noexcept {
        const double inv = 1.0 / na0;
        b0 = nb0 * inv; b1 = nb1 * inv; b2 = nb2 * inv;
        a1 = na1 * inv; a2 = na2 * inv;
    }
    // Angular frequency in radians per sample; the frequency is kept between 5 Hz and 0.45 of the sampling rate,
    // away from DC and Nyquist where the design formulas degenerate.
    static double omega(double fs, double f) noexcept {
        return 2.0 * std::numbers::pi * std::min(std::max(f, 5.0), 0.45 * fs) / fs;
    }

    void lowpass(double fs, double f, double q) noexcept {
        const double w = omega(fs, f), c = std::cos(w), al = std::sin(w) / (2.0 * q);
        set(0.5 * (1.0 - c), 1.0 - c, 0.5 * (1.0 - c), 1.0 + al, -2.0 * c, 1.0 - al);
    }
    void highpass(double fs, double f, double q) noexcept {
        const double w = omega(fs, f), c = std::cos(w), al = std::sin(w) / (2.0 * q);
        set(0.5 * (1.0 + c), -(1.0 + c), 0.5 * (1.0 + c), 1.0 + al, -2.0 * c, 1.0 - al);
    }
    void peak(double fs, double f, double q, double db) noexcept {
        const double A = std::pow(10.0, db / 40.0);
        const double w = omega(fs, f), c = std::cos(w), al = std::sin(w) / (2.0 * q);
        set(1.0 + al * A, -2.0 * c, 1.0 - al * A, 1.0 + al / A, -2.0 * c, 1.0 - al / A);
    }
    // Low shelf with slope S = 1.
    void low_shelf(double fs, double f, double db) noexcept {
        const double A = std::pow(10.0, db / 40.0);
        const double w = omega(fs, f), c = std::cos(w), al = std::sin(w) / std::sqrt(2.0);
        const double sa = 2.0 * std::sqrt(A) * al;
        set(A * ((A + 1.0) - (A - 1.0) * c + sa), 2.0 * A * ((A - 1.0) - (A + 1.0) * c),
            A * ((A + 1.0) - (A - 1.0) * c - sa), (A + 1.0) + (A - 1.0) * c + sa,
            -2.0 * ((A - 1.0) + (A + 1.0) * c), (A + 1.0) + (A - 1.0) * c - sa);
    }
    void high_shelf(double fs, double f, double q, double db) noexcept {
        const double A = std::pow(10.0, db / 40.0);
        const double w = omega(fs, f), c = std::cos(w), al = std::sin(w) / (2.0 * q);
        const double sa = 2.0 * std::sqrt(A) * al;
        set(A * ((A + 1.0) + (A - 1.0) * c + sa), -2.0 * A * ((A - 1.0) + (A + 1.0) * c),
            A * ((A + 1.0) + (A - 1.0) * c - sa), (A + 1.0) - (A - 1.0) * c + sa,
            2.0 * ((A - 1.0) - (A + 1.0) * c), (A + 1.0) - (A - 1.0) * c - sa);
    }
    void allpass(double fs, double f, double q) noexcept {
        const double w = omega(fs, f), c = std::cos(w), al = std::sin(w) / (2.0 * q);
        set(1.0 - al, -2.0 * c, 1.0 + al, 1.0 + al, -2.0 * c, 1.0 - al);
    }
    // Magnitude in dB at a frequency given as cos(w), sin(w), cos(2w) and sin(2w); the power is floored to avoid log of 0.
    double magnitude_db(double cw, double sw, double c2w, double s2w) const noexcept {
        const double nr = b0 + b1 * cw + b2 * c2w, ni = b1 * sw + b2 * s2w;
        const double dr = 1.0 + a1 * cw + a2 * c2w, di = a1 * sw + a2 * s2w;
        return 10.0 * std::log10(std::max(nr * nr + ni * ni, 1e-30) / std::max(dr * dr + di * di, 1e-30));
    }
};

// Dense linear system: in-place LU factorization with partial pivoting, no allocation.
struct BandSolver {
    double lu[MAXIMUS_EQ_MAX_BANDS][MAXIMUS_EQ_MAX_BANDS];
    int pivot[MAXIMUS_EQ_MAX_BANDS];
    int n = 0;

    // Fails (returns false) when the matrix is numerically singular; the caller then uses the targets as bell gains.
    bool factor(int size) noexcept {
        n = size;
        for (int k = 0; k < n; ++k) {
            int best = k;
            for (int r = k + 1; r < n; ++r) if (std::abs(lu[r][k]) > std::abs(lu[best][k])) best = r;
            if (std::abs(lu[best][k]) < 1e-9) return false;
            pivot[k] = best;
            if (best != k) for (int c = 0; c < n; ++c) std::swap(lu[k][c], lu[best][c]);
            for (int r = k + 1; r < n; ++r) {
                const double f = lu[r][k] /= lu[k][k];
                for (int c = k + 1; c < n; ++c) lu[r][c] -= f * lu[k][c];
            }
        }
        return true;
    }
    // Solves lu * x = b in place: x holds the right-hand side on entry and the solution on return.
    void solve(double* x) const noexcept {
        for (int k = 0; k < n; ++k) {
            std::swap(x[k], x[pivot[k]]);
            for (int r = k + 1; r < n; ++r) x[r] -= lu[r][k] * x[k];
        }
        for (int k = n - 1; k >= 0; --k) {
            for (int c = k + 1; c < n; ++c) x[k] -= lu[k][c] * x[c];
            x[k] /= lu[k][k];
        }
    }
};

// Graphic equalizer: one bell per band. Bells are wide (Q = 0.56 x nominal Q) to keep the response smooth between
// centers (ripple about 5 % of the gain with 8 bands, 8 % with 16), so they overlap strongly: the gains solve B g = target
// (B: response of each bell at 1 dB, measured at every center), then a few Newton steps absorb the bells' nonlinearity.
struct UserEqBank {
    // Bell width factor (see above), then a cap on each bell gain that is wider than the user range because
    // overlapping neighbours can require a solved gain larger than the target they produce together.
    static constexpr double kOverlap = 0.56;
    static constexpr double kMaxGainDb = 18.0;
    Biquad channel[2][MAXIMUS_EQ_MAX_BANDS];
    int count = 0;

    void configure(double fs, const MaximusEqualizer& eq) noexcept {
        // Also clears the filter states: a bank is only configured while it is not the audible one.
        *this = {};
        if (maximus_eq::is_flat(eq) || !maximus_eq::valid_bands(eq.bands)) return;
        const int n = eq.bands;
        const double q = kOverlap * maximus_eq::band_q(n);
        // Work arrays on the stack, one entry per usable band: target and solved gains in dB, center frequency,
        // Newton correction, and the cos/sin of w and 2w at each center (shared by all response evaluations).
        double target[MAXIMUS_EQ_MAX_BANDS], gain[MAXIMUS_EQ_MAX_BANDS], hz[MAXIMUS_EQ_MAX_BANDS], step[MAXIMUS_EQ_MAX_BANDS];
        double cw[MAXIMUS_EQ_MAX_BANDS], sw[MAXIMUS_EQ_MAX_BANDS], c2w[MAXIMUS_EQ_MAX_BANDS], s2w[MAXIMUS_EQ_MAX_BANDS];
        int used = 0;
        for (int i = 0; i < n; ++i) {
            const double f = maximus_eq::band_hz(i, n);
            if (f > 0.45 * fs) break; // beyond Nyquist (e.g. a 16 kHz mic)
            hz[used] = f;
            target[used] = gain[used] = eq.gain_tenths[i] * 0.1;
            const double w = 2.0 * std::numbers::pi * f / fs;
            cw[used] = std::cos(w);
            sw[used] = std::sin(w);
            c2w[used] = std::cos(2.0 * w);
            s2w[used] = std::sin(2.0 * w);
            ++used;
        }
        Biquad design[MAXIMUS_EQ_MAX_BANDS];
        const auto clamp = [](double g) { return std::clamp(g, -kMaxGainDb, kMaxGainDb); };
        BandSolver solver;
        // Column i of the matrix: response in dB, at every center, of the bell of band i set to 1 dB.
        for (int i = 0; i < used; ++i) {
            design[i].peak(fs, hz[i], q, 1.0);
            for (int j = 0; j < used; ++j) solver.lu[j][i] = design[i].magnitude_db(cw[j], sw[j], c2w[j], s2w[j]);
        }
        if (solver.factor(used)) {
            solver.solve(gain);
            for (int i = 0; i < used; ++i) gain[i] = clamp(gain[i]);
            for (int pass = 0; pass < 3; ++pass) {
                // Newton step: measure the real summed response of the bells, then correct the gains by the miss.
                for (int i = 0; i < used; ++i) design[i].peak(fs, hz[i], q, gain[i]);
                for (int j = 0; j < used; ++j) {
                    double response = 0.0;
                    for (int i = 0; i < used; ++i) response += design[i].magnitude_db(cw[j], sw[j], c2w[j], s2w[j]);
                    step[j] = target[j] - response;
                }
                solver.solve(step);
                for (int i = 0; i < used; ++i) gain[i] = clamp(gain[i] + step[i]);
            }
        }
        for (int i = 0; i < used; ++i) {
            // Bells below 0.01 dB are inaudible: dropping them saves filters per sample.
            if (std::abs(gain[i]) < 0.01) continue;
            channel[0][count].peak(fs, hz[i], q, gain[i]);
            channel[1][count] = channel[0][count];
            ++count;
        }
    }

    void process(double& l, double& r) noexcept {
        for (int i = 0; i < count; ++i) {
            l = channel[0][i].process(l);
            r = channel[1][i].process(r);
        }
    }

    void reset() noexcept {
        for (auto& side : channel)
            for (auto& band : side) band.reset();
    }
};

// Crossfade between two stable curves, including to the exact bypass (no filter).
// update() is called once per block on the audio thread; the fade lasts 10 ms, so a change never clicks.
struct UserEq {
    UserEqBank banks[2];
    int current = 0;
    MaximusEqualizer target = maximus_eq::flat;
    uint32_t remaining = 0;
    double step = 0.0;

    void update(const MaximusEqualizer& setting, double fs) noexcept {
        if (remaining || maximus_eq::words(setting) == maximus_eq::words(target)) return;
        target = setting;
        banks[1 - current].configure(fs, setting);
        remaining = std::max(1u, static_cast<uint32_t>(0.010 * fs));
        step = 1.0 / remaining;
    }

    // Follower strip (multichannel): takes over the curve and the crossfade that `lead` just started, without
    // recomputing the filters. The states of the incoming bank restart from zero.
    void follow(const UserEq& lead) noexcept {
        if (remaining || maximus_eq::words(lead.target) == maximus_eq::words(target)) return;
        target = lead.target;
        remaining = lead.remaining;
        step = lead.step;
        auto& next = banks[remaining ? 1 - current : current];
        next = lead.banks[remaining ? 1 - lead.current : lead.current];
        next.reset();
    }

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
