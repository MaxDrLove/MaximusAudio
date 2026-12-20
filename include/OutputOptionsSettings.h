#pragma once
#include "MaximusAudio.h"
#include <algorithm>
#include <cmath>
#include <cstring>

// Output options shared by the studio, the sAPO effect and the engine: one definition of the limits and of the
// neutral setting, so that what the studio stores is exactly what the effect accepts.
// Header-only and allocation-free, so it is safe to call from the audio thread.
namespace maximus_output {

// Balance and loudness are percentages; the ceiling is in tenths of a dBTP (true peak), so -10 is -1 dBTP.
// The ceiling is always negative: the limiter never lets true peaks reach full scale.
inline constexpr int kMaxBalance = 100, kMaxLoudness = 100;
inline constexpr int kMinCeilingTenths = -120, kMaxCeilingTenths = -1;
inline constexpr int kDefaultCeilingTenths = -10; // the -1 dBTP ceiling the effect always had
// Neutral options: no channel processing and the default ceiling.
inline constexpr MaximusOutputOptions defaults{0, 0, 0, 0, kDefaultCeilingTenths, {0, 0, 0}};

static_assert(sizeof(MaximusOutputOptions) == 8 * sizeof(uint32_t), "stored format");

// Canonical form: flags are 0 or 1 and the reserved words are zero, so records compare word by word.
inline bool valid(const MaximusOutputOptions& o) noexcept {
    return o.balance >= -kMaxBalance && o.balance <= kMaxBalance && o.loudness >= 0 && o.loudness <= kMaxLoudness &&
           (o.mono == 0 || o.mono == 1) && (o.swap == 0 || o.swap == 1) && o.ceiling_tenths >= kMinCeilingTenths &&
           o.ceiling_tenths <= kMaxCeilingTenths && o.reserved[0] == 0 && o.reserved[1] == 0 && o.reserved[2] == 0;
}

// The nearest valid record, in place: out-of-range values are clamped and the reserved words are zeroed.
inline void sanitize(MaximusOutputOptions& o) noexcept {
    o.balance = std::clamp(o.balance, -kMaxBalance, kMaxBalance);
    o.loudness = std::clamp(o.loudness, 0, kMaxLoudness);
    o.mono = o.mono ? 1 : 0;
    o.swap = o.swap ? 1 : 0;
    o.ceiling_tenths = std::clamp(o.ceiling_tenths, kMinCeilingTenths, kMaxCeilingTenths);
    o.reserved[0] = o.reserved[1] = o.reserved[2] = 0;
}

// Nothing to apply to the channels (the ceiling acts in the limiter): the engine then skips the strip stage.
inline bool channels_untouched(const MaximusOutputOptions& o) noexcept {
    return o.balance == 0 && o.loudness == 0 && o.mono == 0 && o.swap == 0;
}

// True for the neutral record: the engine can then bypass the strip stage and leave the ceiling at its default.
inline bool is_default(const MaximusOutputOptions& o) noexcept {
    return channels_untouched(o) && o.ceiling_tenths == kDefaultCeilingTenths;
}

// Linear gains of the left and right channels for a balance: only the louder side is attenuated, as Windows does.
inline void balance_gains(int balance, double& left, double& right) noexcept {
    const double b = std::clamp(balance, -kMaxBalance, kMaxBalance) / static_cast<double>(kMaxBalance);
    left = b > 0.0 ? 1.0 - b : 1.0;
    right = b < 0.0 ? 1.0 + b : 1.0;
}

// Converts the ceiling from tenths of dB to a linear amplitude: 10^(tenths / 10 / 20).
inline double ceiling_linear(int ceiling_tenths) noexcept {
    return std::pow(10.0, std::clamp(ceiling_tenths, kMinCeilingTenths, kMaxCeilingTenths) / 200.0);
}

// Shelf gains (dB) of the loudness control.
// At 100 %: +6 dB of bass and +3 dB of treble, growing linearly; the shelf frequencies follow below.
inline double loudness_bass_db(int loudness) noexcept { return 0.06 * std::clamp(loudness, 0, kMaxLoudness); }
inline double loudness_treble_db(int loudness) noexcept { return 0.03 * std::clamp(loudness, 0, kMaxLoudness); }
inline constexpr double kLoudnessBassHz = 110.0, kLoudnessTrebleHz = 9000.0;

}
