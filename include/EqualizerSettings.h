#pragma once
// Validation, conversion and migration of the persisted sound settings (graphic equalizer, effect rack, gains).
// The studio checks what it stores with these functions and the sAPO effect checks what it loads with the same
// ones, so a record is accepted on one side exactly when it is accepted on the other. Everything is header-only,
// inline and allocation-free, so it is safe to call from the audio thread as well as from the UI.
#include "MaximusAudio.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>

// Shared by the studio, the sAPO effect and the engine: pure functions, no allocation.
namespace maximus_eq {

// Supported graphic equalizer resolutions; the largest one sizes the fixed gain array of the record.
inline constexpr std::array<int, 4> kBandCounts{8, 16, 24, 32};
inline constexpr int kDefaultBands = kBandCounts.front();
static_assert(kBandCounts.back() == MAXIMUS_EQ_MAX_BANDS);
// Gain limit in tenths of a dB (the unit of the stored gains), and the mask of the effect bits that exist.
inline constexpr int kMaxTenths = MAXIMUS_EQ_MAX_DB * 10;
inline constexpr unsigned kEffectMask = (1u << MAXIMUS_FX_COUNT) - 1;
inline constexpr MaximusEqualizer flat{0, kDefaultBands, {}};
// Neutral settings: flat equalizer, no effects, 0 dB gains, no pitch shift, ambience from the profile, 100 % ambience and width.
inline constexpr MaximusSoundSettings defaults{flat, {}, {}, 0, 0, 0, 0, 0, 100, 100};

// Only the standard resolutions are accepted, so a stored band count always maps to a known frequency grid.
constexpr bool valid_bands(int bands) noexcept {
    return std::find(kBandCounts.begin(), kBandCounts.end(), bands) != kBandCounts.end();
}

// Canonical form: unused bands are 0, which makes word-by-word comparison reliable.
inline bool valid(const MaximusEqualizer& eq) noexcept {
    if ((eq.enabled != 0 && eq.enabled != 1) || !valid_bands(eq.bands)) return false;
    for (int i = 0; i < MAXIMUS_EQ_MAX_BANDS; ++i) {
        const int g = eq.gain_tenths[i];
        if (g < -kMaxTenths || g > kMaxTenths || (i >= eq.bands && g != 0)) return false;
    }
    return true;
}

// Ranges follow the field documentation in MaximusAudio.h; the reserved byte must stay zero.
inline bool valid(const MaximusPreampTuning& t) noexcept {
    return t.drive >= -100 && t.drive <= 100 && t.bias >= -100 && t.bias <= 100 && t.delay_ms <= MAXIMUS_PREAMP_MAX_DELAY_MS && !t.reserved;
}

// Slots beyond the real effect count and every reserved field must be zero, so equal racks compare equal word by word.
inline bool valid(const MaximusEffectRack& fx) noexcept {
    if ((fx.output_mask & ~kEffectMask) || (fx.input_mask & ~kEffectMask) || fx.reserved_mask[0] || fx.reserved_mask[1] ||
        fx.reserved || !valid(fx.output_preamp) || !valid(fx.input_preamp)) return false;
    for (int i = 0; i < MAXIMUS_FX_SLOTS; ++i)
        if (fx.amount[i] > 100 || fx.color[i] > 100 || (i >= MAXIMUS_FX_COUNT && (fx.amount[i] || fx.color[i]))) return false;
    return true;
}

// The whole record: gains in dB, pitch in semitones, ambience and width in percent (0..200, 100 is nominal).
inline bool valid(const MaximusSoundSettings& sound) noexcept {
    return valid(sound.eq) && valid(sound.fx) && sound.reserved[0] == 0 && sound.reserved[1] == 0 &&
           sound.output_gain_db >= -18 && sound.output_gain_db <= 12 && sound.input_gain_db >= -18 && sound.input_gain_db <= 12 &&
           sound.output_pitch >= -12 && sound.output_pitch <= 12 && sound.input_pitch >= -12 && sound.input_pitch <= 12 &&
           sound.ambience >= 0 && sound.ambience < MAXIMUS_AMBIENCE_COUNT && sound.ambience_percent >= 0 && sound.ambience_percent <= 200 &&
           sound.width_percent >= 0 && sound.width_percent <= 200;
}

// True when the equalizer would leave the signal untouched, so the engine can skip it entirely.
inline bool is_flat(const MaximusEqualizer& eq) noexcept {
    return !eq.enabled || std::all_of(eq.gain_tenths, eq.gain_tenths + MAXIMUS_EQ_MAX_BANDS, [](int16_t g) { return g == 0; });
}

// Centers f_i = 20 Hz * 1000^(i / (n - 1)): about 1.4 octave apart with 8 bands, 2/3 octave with 16.
inline double band_hz(int index, int bands) noexcept {
    return 20.0 * std::pow(1000.0, static_cast<double>(index) / (bands - 1));
}
// Q such that the half-gain width equals the spacing between two centers: 0.97 with 8 bands, 2.15 with 16.
inline double band_q(int bands) noexcept {
    const double r = std::pow(1000.0, 1.0 / (bands - 1));
    return std::sqrt(r) / (r - 1.0);
}

// Rounds to the stored unit (tenths of a dB) and saturates at the equalizer limits.
inline int16_t to_tenths(double db) noexcept {
    return static_cast<int16_t>(std::lround(std::clamp(db, -static_cast<double>(MAXIMUS_EQ_MAX_DB), static_cast<double>(MAXIMUS_EQ_MAX_DB)) * 10.0));
}

// Gain in dB at any frequency: linear interpolation between neighbouring bands on the logarithmic frequency axis,
// held constant below the first and above the last band.
inline double curve_db_points(const int16_t* tenths, int n, double hz) noexcept {
    if (n < 2) return 0.0;
    if (!(hz > 0.0)) hz = 20.0; // zero, negative and NaN frequencies read the first band
    const double position = std::clamp(std::log(hz / 20.0) / std::log(1000.0) * (n - 1), 0.0, n - 1.0);
    const int i = std::min(static_cast<int>(position), n - 2);
    const double t = position - i;
    return 0.1 * (tenths[i] + t * (tenths[i + 1] - tenths[i]));
}
// Same curve for a whole record; an invalid band count falls back to the default grid instead of reading past the data.
inline double curve_db(const MaximusEqualizer& eq, double hz) noexcept {
    return curve_db_points(eq.gain_tenths, valid_bands(eq.bands) ? eq.bands : kDefaultBands, hz);
}

// Changes the resolution while keeping the audible curve: the old curve is sampled at the new band centers.
// An unsupported target returns the record unchanged.
inline MaximusEqualizer resample(const MaximusEqualizer& eq, int bands) noexcept {
    MaximusEqualizer out{eq.enabled, bands, {}};
    if (!valid_bands(bands)) return eq;
    for (int i = 0; i < bands; ++i) out.gain_tenths[i] = to_tenths(curve_db(eq, band_hz(i, bands)));
    return out;
}

// SoundV1 settings (3-band EQ): read one last time, then converted.
struct LegacyEqualizer {
    int32_t enabled, parametric, gain_db[3], frequency_hz[3], q_tenths[3];
};
struct LegacySound {
    LegacyEqualizer eq;
    int32_t second_profile, mix_percent, output_gain_db, input_gain_db, output_pitch, input_pitch,
            ambience, ambience_percent, width_percent;
};
static_assert(sizeof(LegacySound) == 20 * sizeof(uint32_t));

namespace detail {
// RBJ analog prototypes (|H|^2 in x = f / f0): enough to sample the old curve.
inline double peak_db(double x, double q, double db) noexcept {
    const double a = std::pow(10.0, db / 40.0), d = (1.0 - x * x) * (1.0 - x * x);
    return 10.0 * std::log10((d + x * x * a * a / (q * q)) / (d + x * x / (a * a * q * q)));
}
inline double shelf_db(double x, double q, double db, bool low) noexcept {
    const double a = std::pow(10.0, db / 40.0), b = x * x * a / (q * q);
    const double lo = (a - x * x) * (a - x * x) + b, hi = (1.0 - a * x * x) * (1.0 - a * x * x) + b;
    return 10.0 * std::log10(a * a * (low ? lo / hi : hi / lo));
}
}

// Response in dB of the old 3-band equalizer at a frequency: either three peaking bands (parametric mode) or
// the fixed low shelf, mid bell and high shelf of the simple mode.
inline double legacy_db(const LegacyEqualizer& eq, double hz) noexcept {
    if (eq.parametric) {
        double sum = 0.0;
        for (int i = 0; i < 3; ++i) sum += detail::peak_db(hz / std::max(eq.frequency_hz[i], 20), std::max(eq.q_tenths[i], 1) * 0.1, eq.gain_db[i]);
        return sum;
    }
    return detail::shelf_db(hz / 200.0, 0.7071, eq.gain_db[0], true) + detail::peak_db(hz / 1000.0, 0.8, eq.gain_db[1]) +
           detail::shelf_db(hz / 4000.0, 0.7071, eq.gain_db[2], false);
}

// Migrates a SoundV1 record: the old curve is sampled on the default band grid. Returns false if the old record
// is out of range.
inline bool upgrade(const LegacySound& old, MaximusSoundSettings& sound) noexcept {
    const auto& e = old.eq;
    for (int i = 0; i < 3; ++i) {
        if (e.gain_db[i] < -MAXIMUS_EQ_MAX_DB || e.gain_db[i] > MAXIMUS_EQ_MAX_DB || e.frequency_hz[i] < 20 ||
            e.frequency_hz[i] > 20000 || e.q_tenths[i] < 1 || e.q_tenths[i] > 100) return false;
    }
    if ((e.enabled != 0 && e.enabled != 1) || (e.parametric != 0 && e.parametric != 1)) return false;
    sound = {{e.enabled, kDefaultBands, {}}, {}, {}, old.output_gain_db, old.input_gain_db,
             old.output_pitch, old.input_pitch, old.ambience, old.ambience_percent, old.width_percent};
    for (int i = 0; i < kDefaultBands; ++i) sound.eq.gain_tenths[i] = to_tenths(legacy_db(e, band_hz(i, kDefaultBands)));
    return valid(sound);
}

// SoundV2 used these same 108 bytes for two layouts: 8/16 gains plus a rack, or 32 gains without a rack.
struct SoundV2 {
    int32_t enabled, bands;
    int16_t gains[16];
    MaximusEffectRack fx;
    int32_t second_profile, mix_percent, output_gain_db, input_gain_db, output_pitch, input_pitch,
            ambience, ambience_percent, width_percent;
};
static_assert(sizeof(SoundV2) == 108 && offsetof(SoundV2, fx) == 40);
static_assert(sizeof(MaximusPreampTuning) == sizeof(uint32_t));
static_assert(sizeof(MaximusEffectRack) == 16 * sizeof(int16_t));
static_assert(offsetof(MaximusSoundSettings, fx) == 72 && sizeof(MaximusSoundSettings) == 140);

// Migrates a SoundV2 record. The band count tells which of the two layouts was stored: with 32 bands the bytes
// where the rack would be hold the upper 16 gains. The result replaces the output only once it is fully valid.
inline bool upgrade(const SoundV2& old, MaximusSoundSettings& sound) noexcept {
    if (old.bands != 8 && old.bands != 16 && old.bands != 32) return false;
    MaximusSoundSettings converted{{old.enabled, old.bands, {}}, {}, {}, old.output_gain_db, old.input_gain_db,
                                   old.output_pitch, old.input_pitch, old.ambience, old.ambience_percent, old.width_percent};
    std::copy_n(old.gains, 16, converted.eq.gain_tenths);
    if (old.bands == 32) std::memcpy(converted.eq.gain_tenths + 16, &old.fx, sizeof(old.fx));
    else converted.fx = old.fx;
    if (!valid(converted)) return false;
    sound = converted;
    return true;
}

// A record viewed as an array of 32-bit words, so two records can be compared word by word.
template<class T> using Words = std::array<uint32_t, sizeof(T) / sizeof(uint32_t)>;
template<class T> constexpr auto words(const T& value) noexcept { return std::bit_cast<Words<T>>(value); }

}
