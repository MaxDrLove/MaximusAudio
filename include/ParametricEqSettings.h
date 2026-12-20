#pragma once
#include "EqualizerSettings.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

// Parametric equalizer shared by the studio, the sAPO effect, the engine and the Auto EQ optimizer. One definition of
// the limits, of the filter design and of the response: the curve drawn in the studio is the curve the engine plays.
// Pure functions without allocation, usable from the audio thread; the design is computed in double precision.
namespace maximus_peq {

// Limits of the stored fields: frequency in Hz, Q in hundredths, gains in tenths of a dB (cuts reach -24 dB, boosts
// +12 dB); the preamp range matches the gains because it must offset the largest boosts.
inline constexpr int kMinHz = 20, kMaxHz = 20000;
inline constexpr int kMinQHundredths = 10, kMaxQHundredths = 2000;
inline constexpr int kMinGainTenths = -240, kMaxGainTenths = 120;
inline constexpr int kMinPreampTenths = -240, kMaxPreampTenths = 120;
// Q of a second-order Butterworth section: 1 / sqrt(2), the flattest pass band without a resonance peak.
inline constexpr double kButterworthQ = 0.70710678118654752;
// Disabled, empty record.
inline constexpr MaximusParametricEq off{};

static_assert(sizeof(MaximusPeqFilter) == 3 * sizeof(uint32_t) && sizeof(MaximusParametricEq) == 52 * sizeof(uint32_t),
              "stored format");

// Only the peak and the shelves have a gain; the high-pass and the low-pass are defined by frequency and Q alone.
constexpr bool uses_gain(int type) noexcept {
    return type == MAXIMUS_PEQ_PEAK || type == MAXIMUS_PEQ_LOW_SHELF || type == MAXIMUS_PEQ_HIGH_SHELF;
}

// One filter in canonical form: known type, fields in range, no gain on the pass filters, reserved field zero.
inline bool valid(const MaximusPeqFilter& f) noexcept {
    return f.type < MAXIMUS_PEQ_TYPE_COUNT && f.hz >= kMinHz && f.hz <= kMaxHz && f.q_hundredths >= kMinQHundredths &&
           f.q_hundredths <= kMaxQHundredths && f.gain_tenths >= kMinGainTenths && f.gain_tenths <= kMaxGainTenths &&
           (uses_gain(f.type) || f.gain_tenths == 0) && f.reserved == 0;
}

// Canonical form: the filters beyond `count` are zero, which makes word-by-word comparison reliable.
inline bool valid(const MaximusParametricEq& eq) noexcept {
    if ((eq.enabled != 0 && eq.enabled != 1) || eq.count < 0 || eq.count > MAXIMUS_PEQ_MAX_FILTERS || eq.reserved != 0 ||
        eq.preamp_tenths < kMinPreampTenths || eq.preamp_tenths > kMaxPreampTenths) return false;
    const MaximusPeqFilter zero{};
    for (int i = 0; i < MAXIMUS_PEQ_MAX_FILTERS; ++i) {
        const bool ok = i < eq.count ? valid(eq.filter[i]) : std::memcmp(&eq.filter[i], &zero, sizeof(zero)) == 0;
        if (!ok) return false;
    }
    return true;
}

// The nearest valid record: out-of-range values are clamped, filters of an unknown type are dropped.
inline void sanitize(MaximusParametricEq& eq) noexcept {
    MaximusParametricEq out{};
    out.enabled = eq.enabled ? 1 : 0;
    out.preamp_tenths = std::clamp(eq.preamp_tenths, kMinPreampTenths, kMaxPreampTenths);
    const int count = std::clamp<int>(eq.count, 0, MAXIMUS_PEQ_MAX_FILTERS);
    for (int i = 0; i < count; ++i) {
        const MaximusPeqFilter& f = eq.filter[i];
        if (f.type >= MAXIMUS_PEQ_TYPE_COUNT) continue;
        MaximusPeqFilter& o = out.filter[out.count++];
        o.type = f.type;
        o.hz = std::clamp<uint32_t>(f.hz, kMinHz, kMaxHz);
        o.q_hundredths = static_cast<uint16_t>(std::clamp<int>(f.q_hundredths, kMinQHundredths, kMaxQHundredths));
        o.gain_tenths = uses_gain(f.type) ? static_cast<int16_t>(std::clamp<int>(f.gain_tenths, kMinGainTenths, kMaxGainTenths)) : int16_t{0};
    }
    eq = out;
}

// A peak or shelf set to 0 dB does nothing and costs no processing.
inline bool is_identity(const MaximusPeqFilter& f) noexcept { return uses_gain(f.type) && f.gain_tenths == 0; }

// Nothing to apply: the engine then skips the stage altogether.
inline bool is_off(const MaximusParametricEq& eq) noexcept {
    return !eq.enabled || (eq.preamp_tenths == 0 && std::all_of(eq.filter, eq.filter + eq.count, is_identity));
}

// Linear gain of the preamp (tenths of dB).
inline double preamp_gain(const MaximusParametricEq& eq) noexcept { return std::pow(10.0, eq.preamp_tenths / 200.0); }

// Normalized biquad (a0 = 1), RBJ cookbook with Q for every type; frequencies are limited to 0.45 of the sampling rate.
struct Coefficients {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
};

// Designs one section: the shelves and the pass filters follow the RBJ cookbook, and the default case is the bell.
// The frequency is clamped inside the design, so a filter near the Nyquist frequency stays stable.
inline Coefficients design(int type, double hz, double q, double gain_db, double fs) noexcept {
    const double w = 2.0 * std::numbers::pi * std::clamp(hz, 5.0, 0.45 * fs) / fs;
    const double c = std::cos(w), al = std::sin(w) / (2.0 * q);
    const double A = std::pow(10.0, gain_db / 40.0);
    const double sa = 2.0 * std::sqrt(A) * al;
    double b0, b1, b2, a0, a1, a2;
    switch (type) {
    case MAXIMUS_PEQ_LOW_SHELF:
        b0 = A * ((A + 1.0) - (A - 1.0) * c + sa);
        b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * c);
        b2 = A * ((A + 1.0) - (A - 1.0) * c - sa);
        a0 = (A + 1.0) + (A - 1.0) * c + sa;
        a1 = -2.0 * ((A - 1.0) + (A + 1.0) * c);
        a2 = (A + 1.0) + (A - 1.0) * c - sa;
        break;
    case MAXIMUS_PEQ_HIGH_SHELF:
        b0 = A * ((A + 1.0) + (A - 1.0) * c + sa);
        b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * c);
        b2 = A * ((A + 1.0) + (A - 1.0) * c - sa);
        a0 = (A + 1.0) - (A - 1.0) * c + sa;
        a1 = 2.0 * ((A - 1.0) - (A + 1.0) * c);
        a2 = (A + 1.0) - (A - 1.0) * c - sa;
        break;
    case MAXIMUS_PEQ_HIGH_PASS:
        b0 = 0.5 * (1.0 + c);
        b1 = -(1.0 + c);
        b2 = b0;
        a0 = 1.0 + al;
        a1 = -2.0 * c;
        a2 = 1.0 - al;
        break;
    case MAXIMUS_PEQ_LOW_PASS:
        b0 = 0.5 * (1.0 - c);
        b1 = 1.0 - c;
        b2 = b0;
        a0 = 1.0 + al;
        a1 = -2.0 * c;
        a2 = 1.0 - al;
        break;
    default:
        b0 = 1.0 + al * A;
        b1 = -2.0 * c;
        b2 = 1.0 - al * A;
        a0 = 1.0 + al / A;
        a1 = -2.0 * c;
        a2 = 1.0 - al / A;
        break;
    }
    const double inv = 1.0 / a0;
    return {b0 * inv, b1 * inv, b2 * inv, a1 * inv, a2 * inv};
}

// Same design from a stored filter, converting its units (hundredths of Q, tenths of dB).
inline Coefficients design(const MaximusPeqFilter& f, double fs) noexcept {
    return design(f.type, f.hz, f.q_hundredths * 0.01, f.gain_tenths * 0.1, fs);
}

// |H|^2 of a section on the unit circle at angle w, from cos(w), sin(w), cos(2w) and sin(2w).
inline double power_gain(const Coefficients& c, double cw, double sw, double c2w, double s2w) noexcept {
    const double nr = c.b0 + c.b1 * cw + c.b2 * c2w, ni = c.b1 * sw + c.b2 * s2w;
    const double dr = 1.0 + c.a1 * cw + c.a2 * c2w, di = c.a1 * sw + c.a2 * s2w;
    return std::max(nr * nr + ni * ni, 1e-30) / std::max(dr * dr + di * di, 1e-30);
}

// Response of one section in dB at a frequency; |H|^2 is floored so a notch never gives minus infinity.
inline double magnitude_db(const Coefficients& c, double hz, double fs) noexcept {
    const double w = 2.0 * std::numbers::pi * hz / fs;
    return 10.0 * std::log10(power_gain(c, std::cos(w), std::sin(w), std::cos(2.0 * w), std::sin(2.0 * w)));
}

// Response of the whole stage in dB, preamp included; 0 dB when the stage is off.
inline double response_db(const MaximusParametricEq& eq, double hz, double fs) noexcept {
    if (is_off(eq)) return 0.0;
    double db = eq.preamp_tenths * 0.1;
    for (int i = 0; i < eq.count; ++i) {
        if (!is_identity(eq.filter[i])) db += magnitude_db(design(eq.filter[i], fs), hz, fs);
    }
    return db;
}

}
