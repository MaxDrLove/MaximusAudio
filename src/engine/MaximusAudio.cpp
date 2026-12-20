// Deterministic processing: no threads, no allocation or locks in the audio path.
#define MAXIMUS_BUILDING_DLL
#include "MaximusAudio.h"
#include "EqualizerSettings.h"
#include "MaximusRoom.h"
#include "OutputOptionsSettings.h"
#include "OutputStage.h"
#include "ParametricEqSettings.h"
#include "ToneStage.h"

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#endif

#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
  #include <immintrin.h>
  #define MAXIMUS_X86 1
#else
  #define MAXIMUS_X86 0
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <new>
#include <vector>

namespace {

constexpr double kPi          = 3.14159265358979323846;
constexpr double kTwoPi       = 2.0 * kPi;
constexpr double kHeadRadius  = 0.0875;  // m (average head)
constexpr double kSoundSpeed  = 343.0;
constexpr double kVirtualDeg  = 30.0;
constexpr double kLaptopHalfSpan = 13.0; // half-span of the real speakers the transaural equalizer is fitted on, degrees
constexpr double kShufflerReg = 0.6;     // regularization of the headphone-mode equalization
constexpr double kOffDb       = -120.0;  // "muted" value of the tables
constexpr double kCrossfeedGain = 0.373; // opposite-ear level at low frequencies: 4.5 dB below the direct path
constexpr double kAlignSlew   = 1.0 / 400.0;  // delay change per sample of the alignment: about 4 cents of pitch

inline double clampd(double x, double lo, double hi) noexcept { return x < lo ? lo : (x > hi ? hi : x); }
inline double db_to_lin(double db) noexcept { return db <= kOffDb + 1.0 ? 0.0 : std::pow(10.0, db / 20.0); }
inline double block_coef(double n, double tau_s, double fs) noexcept { return 1.0 - std::exp(-n / (tau_s * fs)); }
inline double deg2rad(double d) noexcept { return d * kPi / 180.0; }
inline double wrap_pi(double x) noexcept {
    while (x > kPi) x -= kTwoPi;
    while (x < -kPi) x += kTwoPi;
    return x;
}
inline bool finite2(double a, double b) noexcept { return std::isfinite(a) && std::isfinite(b); }

}
#include "UserEqualizer.h"
#include "EffectRack.h"
namespace {
using maximus_dsp::Biquad;
using maximus_dsp::UserEq;

// First-order filter: y = b0 x + b1 x[n-1] - a1 y[n-1].
struct FirstOrder {
    double b0 = 1.0, b1 = 0.0, a1 = 0.0, z1 = 0.0;
    inline double process(double x) noexcept {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y;
        return y;
    }
    void reset() noexcept { z1 = 0.0; }
    void copy_coefs(const FirstOrder& o) noexcept { b0 = o.b0; b1 = o.b1; a1 = o.a1; }
};

struct OnePole {
    double a = 1.0, z = 0.0;
    void set(double fs, double fc) noexcept { a = 1.0 - std::exp(-kTwoPi * fc / fs); }
    inline double process(double x) noexcept { z += a * (x - z); return z; }
    void reset() noexcept { z = 0.0; }
};

// Circular delay line (power-of-two size). tap(0) = last pushed sample.
struct DelayLine {
    std::vector<float> buf;
    uint32_t mask = 0;
    uint32_t w = 0;

    void init(uint32_t min_len) {
        uint32_t n = 16;
        while (n < min_len + 4u) n <<= 1;
        buf.assign(n, 0.0f);
        mask = n - 1u;
        w = 0;
    }
    void reset() noexcept { std::fill(buf.begin(), buf.end(), 0.0f); w = 0; }
    inline void push(double x) noexcept { buf[w & mask] = static_cast<float>(x); ++w; }
    inline double tap(uint32_t d) const noexcept { return buf[(w - 1u - d) & mask]; }
    inline double tapf(double d) const noexcept {
        if (d < 0.0) d = 0.0;
        const uint32_t i = static_cast<uint32_t>(d);
        const double fr = d - static_cast<double>(i);
        const double a = buf[(w - 1u - i) & mask];
        const double b = buf[(w - 2u - i) & mask];
        return a + fr * (b - a);
    }
};

// Brown and Duda (1998) head shadow: H(s) = (alpha s + 2 w0) / (s + 2 w0), w0 = c / a,
// alpha(theta) = 1.05 + 0.95 cos(1.2 theta), theta = angle between the source and the ear axis.
inline double bd_alpha(double theta_rad) noexcept { return 1.05 + 0.95 * std::cos(1.2 * theta_rad); }

inline FirstOrder head_shadow(double fs, double alpha) noexcept {
    const double k = (kSoundSpeed / kHeadRadius) / fs;
    FirstOrder f;
    f.b0 = (alpha + k) / (1.0 + k);
    f.b1 = (k - alpha) / (1.0 + k);
    f.a1 = (k - 1.0) / (1.0 + k);
    return f;
}

// num / den for two filters with the same denominator (same k): the result stays stable.
inline FirstOrder fo_ratio(const FirstOrder& num, const FirstOrder& den) noexcept {
    FirstOrder f;
    f.b0 = num.b0 / den.b0;
    f.b1 = num.b1 / den.b0;
    f.a1 = den.b1 / den.b0;
    return f;
}

inline FirstOrder fo_inverse(const FirstOrder& h) noexcept {
    FirstOrder f;
    f.b0 = 1.0 / h.b0;
    f.b1 = h.a1 / h.b0;
    f.a1 = h.b1 / h.b0;
    return f;
}

// Interaural time difference (Woodworth), in samples.
inline double itd_samples(double fs, double lat_rad) noexcept {
    return (kHeadRadius / kSoundSpeed) * (lat_rad + std::sin(lat_rad)) * fs;
}

inline void speaker_pair_shadows(double fs, double deg, FirstOrder& near_f, FirstOrder& far_f) noexcept {
    near_f = head_shadow(fs, bd_alpha(deg2rad(90.0 - deg)));
    far_f  = head_shadow(fs, bd_alpha(deg2rad(90.0 + deg)));
}

// Gain of the spatial equalizer bell (virtual speakers at +/-v_deg) for real speakers at +/-p_deg, when g13_db is its
// gain for the laptop reference of +/-13 deg: the same Brown-Duda levels at 1.5 kHz as the bell is fitted on, scaled
// to the reference. Speakers that are already wide apart need no widening (0 dB), very close ones need the most.
inline double xtc_span_gain_db(double v_deg, double g13_db, double p_deg) noexcept {
    const double w = kTwoPi * 1500.0;
    const double w0 = kSoundSpeed / kHeadRadius;
    const std::complex<double> jw(0.0, w);
    const auto head = [&](double theta) noexcept { return (bd_alpha(theta) * jw + 2.0 * w0) / (jw + 2.0 * w0); };
    // Crossed over direct path of a speaker at +/-deg.
    const auto cross = [&](double deg) noexcept {
        const double lat = deg2rad(deg);
        const double itd = (kHeadRadius / kSoundSpeed) * (lat + std::sin(lat));
        return head(deg2rad(90.0 + deg)) * std::polar(1.0, -w * itd) / head(deg2rad(90.0 - deg));
    };
    const auto level_db = [&](double v, double p) noexcept {
        const std::complex<double> rv = cross(v), rp = cross(p);
        return 20.0 * std::log10(std::abs(1.0 - rv) * std::abs(1.0 + rp) / (std::abs(1.0 + rv) * std::abs(1.0 - 0.85 * rp)));
    };
    const double ref = level_db(v_deg, 13.0);
    if (!(std::abs(ref) > 0.2)) return g13_db;
    const auto scaled = [&](double p) noexcept { return g13_db * level_db(v_deg, p) / ref; };
    // The model rises again for very wide speakers (the interaural delay wraps its 1.5 kHz phase): the gain stops at
    // the lowest value it reached.
    double g = scaled(p_deg);
    for (double p = 14.0; p < p_deg; p += 1.0) g = std::min(g, scaled(p));
    return std::isfinite(g) ? clampd(g, 0.0, 12.0) : g13_db;
}

// Parameters of one [mode][profile] preset (also used as the smoothed state).
struct Preset {
    double width;
    double f_lock;    // below this frequency (Hz) the bass is made mono (-6 dB Linkwitz-Riley)
    double xtc_deg;   // half-angle of the virtual speakers in Transaural mode
    double er_db;
    double rev_db;
    double rt_scale;  // factor applied to the RT60 of the real room
    double ls_hz;
    double ls_db;
    double dlg_db;    // voice boost (2.5 kHz, center channel)
    double pres_db;   // detail presence (3.5 kHz)
    double vbass;
    double night;
    // Functions of the output modes 3 to 7 (0 = off) and damping of the late reverb; the presets below leave them unset.
    double mono = 0.0;          // 1 = side channel removed
    double lap = 0.0;           // 1 = small-speaker high-pass on the mono part
    double car = 0.0;           // 1 = cabin: driver time alignment and smoothed response
    double sbd = 0.0;           // 1 = soundbar: side channel dipped in the speech band
    double damp_hz = 7000.0;    // high-frequency damping of the late reverb
};

constexpr double kOff = kOffDb;
// Room levels calibrated on the measured impulse response (analyze bench): headphones
// direct-to-reflections 12 dB (Fidelity) to 8 dB (Immersion), late reverb 18 to 13 dB below the direct sound;
// real speakers: 17 to 26 dB below the direct sound (the real room already adds its own).
constexpr Preset kPresets[3][MAXIMUS_PROFILE_COUNT] = {
    {   // Headphones: binaural rendering of two virtual speakers at +/-30 deg in a small room
        {1.00,  80.0,  0.0,  -7.0,  -7.0, 1.0, 150.0,  0.0, 0.0, 0.0, 0.0, 0.0},
        {1.15,  80.0,  0.0,  -3.0,  -2.0, 1.2, 150.0,  0.0, 0.0, 0.0, 0.0, 0.0},
        {1.10,  80.0,  0.0,  -9.5,  kOff, 1.0, 120.0, -2.0, 0.0, 2.5, 0.0, 0.0},
        {0.85,  80.0,  0.0, -11.0, -12.0, 0.8, 200.0, -2.0, 4.5, 0.0, 0.0, 0.0},
        {1.00,  80.0,  0.0,  -8.0,  -8.0, 1.0, 150.0, -4.0, 2.0, 0.0, 0.0, 1.0},
        {1.05,  85.0,  0.0,  -8.0, -10.0, 0.9, 130.0,  1.0, 0.0, 0.5, 0.0, 0.0},
        {1.22,  80.0,  0.0,  -4.0,  -3.0, 1.3, 110.0,  2.5, 1.5, 0.0, 0.0, 0.0},
        {1.12,  90.0,  0.0,  -8.0, -20.0, 0.7, 120.0, -0.5, 0.5, 1.5, 0.0, 0.0},
        {0.72, 100.0,  0.0, -16.0,  kOff, 0.7, 170.0, -2.5, 3.0, 0.0, 0.0, 0.3},
        {1.20,  80.0,  0.0,  -3.5,  -2.0, 1.5, 150.0,  1.0, 0.0, 1.0, 0.0, 0.0},
        {1.07,  70.0,  0.0, -11.0, -15.0, 0.9, 150.0,  0.0, 0.0, 0.0, 0.0, 0.0}, // GOD: no center EQ, short room
    },
    {   // Speakers: widening above 500 Hz, reflections, virtual bass
        {1.15, 110.0,  0.0, -16.0, -19.0, 1.0, 150.0,  0.0, 0.0, 0.0, 0.0, 0.0},
        {1.60, 110.0,  0.0, -11.0, -14.0, 1.2, 150.0,  0.0, 0.0, 0.0, 0.8, 0.0},
        {1.30, 110.0,  0.0, -15.0,  kOff, 1.0, 120.0, -2.0, 0.0, 2.5, 0.4, 0.0},
        {0.85, 110.0,  0.0, -21.0, -24.0, 0.8, 200.0, -2.0, 4.5, 0.0, 0.3, 0.0},
        {1.10, 110.0,  0.0, -17.0, -21.0, 1.0, 150.0, -4.0, 2.0, 0.0, 0.6, 1.0},
        {1.20, 100.0,  0.0, -19.0, -22.0, 0.9, 130.0,  1.0, 0.0, 0.5, 0.2, 0.0},
        {1.65, 110.0,  0.0, -12.0, -15.0, 1.3, 110.0,  2.5, 1.5, 0.0, 0.8, 0.0},
        {1.38, 100.0,  0.0, -16.0, -26.0, 0.7, 120.0, -0.5, 0.5, 1.5, 0.3, 0.0},
        {0.75, 120.0,  0.0, -26.0,  kOff, 0.7, 170.0, -2.5, 3.0, 0.0, 0.0, 0.3},
        {1.50, 105.0,  0.0, -12.0, -12.0, 1.5, 150.0,  1.0, 0.0, 1.0, 0.5, 0.0},
        {1.12,  75.0,  0.0, -25.0, -31.0, 0.8, 150.0,  0.0, 0.0, 0.0, 0.0, 0.0},
    },
    {   // Transaural: spatial equalizer (virtual speakers at +/-xtc_deg) for close speakers (laptop)
        {1.00, 150.0, 20.0, -16.0, -20.0, 1.0, 150.0,  0.0, 0.0, 0.0, 0.0, 0.0},
        {1.00, 150.0, 28.0, -11.0, -17.0, 1.2, 150.0,  0.0, 0.0, 0.0, 0.8, 0.0},
        {1.00, 150.0, 25.0, -15.0,  kOff, 1.0, 120.0, -2.0, 0.0, 2.5, 0.4, 0.0},
        {0.85, 150.0, 18.0, -21.0, -24.0, 0.8, 200.0, -2.0, 4.5, 0.0, 0.3, 0.0},
        {1.00, 150.0, 22.0, -17.0, -22.0, 1.0, 150.0, -4.0, 2.0, 0.0, 0.6, 1.0},
        {1.00, 140.0, 21.0, -19.0, -22.0, 0.9, 130.0,  1.0, 0.0, 0.5, 0.2, 0.0},
        {1.05, 145.0, 30.0, -12.0, -15.0, 1.3, 110.0,  2.5, 1.5, 0.0, 0.8, 0.0},
        {1.02, 145.0, 24.0, -16.0, -26.0, 0.7, 120.0, -0.5, 0.5, 1.5, 0.3, 0.0},
        {0.78, 150.0, 16.0, -26.0,  kOff, 0.7, 170.0, -2.5, 3.0, 0.0, 0.0, 0.3},
        {1.03, 140.0, 27.0, -12.0, -12.0, 1.5, 150.0,  1.0, 0.0, 1.0, 0.5, 0.0},
        {1.00, 115.0, 18.0, -25.0, -31.0, 0.8, 150.0,  0.0, 0.0, 0.0, 0.0, 0.0},
    },
};

// Four renderers: 0 virtual speakers over headphones, 1 speakers, 2 transaural, 3 crossfeed over headphones.
// Modes 3 to 7 take the preset of a base mode and add their own function on top (shape_for_mode).
constexpr uint32_t kTopologyCount = 4;
constexpr uint32_t kTopology[MAXIMUS_OUTPUT_COUNT] = {0, 1, 2, 3, 2, 2, 1, 1};
constexpr uint32_t kBaseMode[MAXIMUS_OUTPUT_COUNT] = {0, 1, 2, 0, 2, 2, 1, 1};
constexpr bool headphone_topology(uint32_t topology) noexcept { return topology == 0u || topology == 3u; }

constexpr double kCarDelayMs = 2.2;   // extra path of the far side of a left-hand-drive cabin
constexpr double kCarTrimDb  = -2.5;  // level of the near (left) speakers at the driver

inline double add_db(double level_db, double delta_db) noexcept {
    return level_db <= kOffDb + 1.0 ? level_db : level_db + delta_db;
}

inline void shape_for_mode(uint32_t m, Preset& t) noexcept {
    switch (m) {
    case MAXIMUS_OUTPUT_CROSSFEED:  // headphones for long listening: the crossfeed does the work, a quieter room
        t.er_db = add_db(t.er_db, -3.0);
        t.rev_db = add_db(t.rev_db, -4.0);
        break;
    case MAXIMUS_OUTPUT_SOUNDBAR:   // wide stage, mild widening, speech band kept in the center
        t.width *= 1.25;
        t.xtc_deg = clampd(t.xtc_deg, 16.0, 20.0);
        t.dlg_db += 3.0;
        t.sbd = 1.0;
        break;
    case MAXIMUS_OUTPUT_LAPTOP:     // small drivers: bass carried by harmonics, body and presence, limited widening
        t.width = std::min(t.width, 1.0);
        t.xtc_deg = std::min(t.xtc_deg, 20.0);
        t.ls_hz = 200.0;
        t.ls_db += 3.0;
        t.pres_db += 1.5;
        t.vbass = std::max(t.vbass, 1.0);
        t.lap = 1.0;
        break;
    case MAXIMUS_OUTPUT_CAR:        // cabin: narrower stage, quieter room, image on the driver
        t.width *= 0.85;
        t.er_db = add_db(t.er_db, -4.0);
        t.rev_db = add_db(t.rev_db, -6.0);
        t.car = 1.0;
        break;
    case MAXIMUS_OUTPUT_MONO:       // one speaker: mono mix, dry room, clearer mids
        t.er_db = add_db(t.er_db, -6.0);
        t.rev_db = add_db(t.rev_db, -6.0);
        t.pres_db += 2.0;
        t.dlg_db += 1.5;
        t.mono = 1.0;
        break;
    default:
        break;
    }
}

// Early reflection: delay (ms), level (dB), arrival side (+1 = same side as the source channel),
// lateral angle (deg) used for the interaural time difference.
struct Reflection { double ms; double db; int side; double lat_deg; };
constexpr Reflection kReflections[8] = {
    { 3.1,  -2.0, +1, 30.0}, { 5.9,  -4.0, +1, 65.0}, { 8.3,  -5.0, +1, 20.0}, {10.7,  -6.0, -1, 55.0},
    {13.9,  -7.0, +1, 70.0}, {17.3,  -8.0, +1, 10.0}, {21.1,  -9.0, -1, 50.0}, {25.7, -10.0, -1, 10.0},
};

struct Tap { uint32_t ch; uint32_t d; double g; };

// Ambiences 4 to 10 (index = ambience - 4): reflection pattern (mirrored for the right channel), level of the
// reflections and of the late reverb for headphones, RT60, damping and pre-delay of the late reverb.
struct Venue {
    uint32_t count;
    Reflection refl[8];
    double er_db, rev_db, rt60_s, damp_hz, pre_ms;
};
constexpr Venue kVenues[MAXIMUS_AMBIENCE_MY_ROOM - MAXIMUS_AMBIENCE_CATHEDRAL] = {
    {8, {{26.0,  -4.0, +1, 75.0}, {41.0,  -5.0, -1, 60.0}, {63.0,  -6.5, -1, 80.0}, {88.0,  -8.0, +1, 50.0},
         {117.0, -9.0, +1, 70.0}, {140.0, -10.0, -1, 40.0}, {163.0, -11.5, +1, 60.0}, {190.0, -13.0, -1, 30.0}},
     -6.0, -2.0, 5.5, 9000.0, 35.0},   // cathedral: very long, dark, far reflections
    {8, {{2.4,  -2.0, +1, 35.0}, {4.1,  -3.5, +1, 60.0}, {5.8,  -4.5, -1, 25.0}, {7.9,  -5.5, +1, 70.0},
         {10.2, -7.0, -1, 50.0}, {12.6, -8.0, +1, 20.0}, {15.5, -9.5, -1, 45.0}, {18.8, -11.0, -1, 15.0}},
     -7.0, -10.0, 0.45, 5000.0, 8.0},  // jazz club: short, warm, close walls
    {8, {{7.5,  -6.0, +1, 75.0}, {11.0, -7.0, -1, 55.0}, {14.5, -7.5, +1, 80.0}, {18.0, -8.5, -1, 60.0},
         {21.5, -9.0, +1, 70.0}, {25.0, -10.0, -1, 50.0}, {28.5, -11.0, +1, 65.0}, {32.0, -12.0, -1, 45.0}},
     -10.0, -13.0, 0.5, 6000.0, 14.0}, // cinema: controlled, wide lateral reflections
    {4, {{2.8,  -6.0, +1, 10.0}, {71.0, -17.0, -1, 55.0}, {112.0, -20.0, +1, 70.0}, {158.0, -24.0, -1, 40.0}},
     -14.0, -30.0, 0.15, 8000.0, 60.0},// open air: ground bounce, a few far reflections, almost no tail
    {8, {{1.1,  -1.5, +1, 30.0}, {1.8,  -2.5, +1, 20.0}, {2.6,  -3.0, -1, 70.0}, {3.5,  -4.0, +1, 55.0},
         {4.5,  -4.5, -1, 40.0}, {5.6,  -5.5, -1, 80.0}, {6.9,  -6.5, +1, 25.0}, {8.4,  -7.5, -1, 60.0}},
     -4.0, -7.0, 1.1, 14000.0, 3.0},   // bathroom: short, bright, dense tiles
    {8, {{0.55, -1.5, +1, 70.0}, {0.9,  -2.0, -1, 55.0}, {1.4,  -3.0, -1, 80.0}, {1.9,  -4.0, +1, 40.0},
         {2.5,  -5.0, +1, 65.0}, {3.1,  -6.0, -1, 50.0}, {3.7,  -7.0, +1, 75.0}, {4.2,  -8.5, -1, 30.0}},
     -9.0, -16.0, 0.09, 2500.0, 1.5},  // car cabin: tiny, upholstery
    {8, {{45.0, -5.0, +1, 60.0}, {78.0, -7.0, -1, 45.0}, {120.0, -6.0, +1, 70.0}, {165.0, -9.0, +1, 50.0},
         {210.0, -8.0, -1, 80.0}, {275.0, -11.0, -1, 35.0}, {340.0, -10.0, +1, 65.0}, {395.0, -13.0, -1, 55.0}},
     -8.0, -4.0, 3.5, 8000.0, 45.0},   // stadium: long, diffuse, late echoes
};

// Early reflections of one ambience: for each ear, the taps coming from its own side (near) and from the other side
// (far, shadowed by the head).
constexpr uint32_t kBankTaps  = 16;
constexpr uint32_t kBankCount = 10;  // 0 original pattern, 1 to 7 the venues, 8 and 9 alternate for the room of the user
constexpr uint32_t kBankUser  = 8;
struct TapBank {
    uint32_t n_near[2] = {0, 0};
    uint32_t n_far[2] = {0, 0};
    Tap near_taps[2][kBankTaps] = {};
    Tap far_taps[2][kBankTaps] = {};
    uint32_t pre_delay = 480;  // of the late reverb input
};

// First-order image source of a speaker of the room of the user, as a tap (delay and interaural delay in samples;
// ear 2 = near the median plane: both ears, no head shadow).
struct ImageTap { uint32_t ch, ear, delay, itd; double g; };

constexpr double kRoomQ = 3.0;        // directivity factor of a loudspeaker in a room
constexpr double kAlignMaxS = 0.010;  // longest compensation of the different distances of the speakers

// What the engine derives from a MaximusRoom (audio thread, when the room changes).
struct RoomPlan {
    double rt60 = 0.46;                 // Eyring, s
    double volume = 58.5, absorption = 0.19;
    double er_energy = 1.0;             // first-order reflections over direct sound, energy
    double rev_ratio = 1.0;             // reverberant over direct energy at the listener (Sabine)
    double pre_ms = 10.0;               // onset of the late reverb: 1.4 mean free paths
    double az[2] = {deg2rad(kVirtualDeg), -deg2rad(kVirtualDeg)};  // virtual speakers: rad, positive = left, yaw included
    double el = 0.0;                    // mean elevation of the speakers, rad
    double dly[2] = {0.0, 0.0};         // headphones: the farther speaker is heard later (samples)
    double gain[2] = {1.0, 1.0};        // headphones: distance gain relative to the geometric mean distance
    double half_span_deg = 30.0;        // real speakers, seen from the listener
    double align_dly[2] = {0.0, 0.0};   // loudspeakers: the nearer one waits for the farther one (samples)
    double align_gain[2] = {1.0, 1.0};  // loudspeakers: and plays quieter
    ImageTap img[12] = {};
    uint32_t n_img = 0;
    double er_db = -8.0, rev_db = -13.0, damp_hz = 7000.0;  // set by calibrate()

    // The default room has the levels of the original living room: the other rooms are placed relative to it.
    void calibrate(const RoomPlan& ref) noexcept {
        er_db = clampd(-8.0 + 10.0 * std::log10(er_energy / ref.er_energy), -24.0, -2.0);
        rev_db = clampd(-13.0 + 10.0 * std::log10(rev_ratio / ref.rev_ratio), -30.0, -2.0);
        const double open = (1.0 - absorption) / (1.0 - ref.absorption);
        damp_hz = clampd(7000.0 * open * open * std::pow(volume / ref.volume, -0.15), 1800.0, 12000.0);
    }
};

inline void plan_room(const MaximusRoom& r, double fs, RoomPlan& p) noexcept {
    const double size[3] = {r.width_m, r.depth_m, r.height_m};
    const double lis[3] = {r.listener_m[0], r.listener_m[1], r.listener_m[2]};
    const double yaw = deg2rad(r.listener_yaw_deg);

    double alpha[MAXIMUS_ROOM_SURFACES];
    double area = 0.0, absorbed = 0.0;
    for (int i = 0; i < MAXIMUS_ROOM_SURFACES; ++i) {
        alpha[i] = clampd(r.absorption[i], maximus_room::kMinAbsorption, maximus_room::kMaxAbsorption);
        const double a = maximus_room::SurfaceArea(r, i);
        area += a;
        absorbed += a * alpha[i];
    }
    p.volume = size[0] * size[1] * size[2];
    p.absorption = absorbed / area;
    p.rt60 = maximus_room::Rt60(r);
    p.pre_ms = clampd(1400.0 * (4.0 * p.volume / area) / kSoundSpeed, 4.0, 60.0);

    double spk[2][3], dist[2], elev_s[2];
    for (int s = 0; s < 2; ++s) {
        double v[3];
        for (int a = 0; a < 3; ++a) {
            spk[s][a] = r.speaker_m[s][a];
            v[a] = spk[s][a] - lis[a];
        }
        dist[s] = std::max(0.2, std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]));
        p.az[s] = -wrap_pi(std::atan2(v[0], -v[1]) - yaw);  // the room counts to the right, the engine to the left
        elev_s[s] = std::atan2(v[2], std::hypot(v[0], v[1]));
    }
    p.el = 0.5 * (elev_s[0] + elev_s[1]);
    const double r_min = std::min(dist[0], dist[1]), r_max = std::max(dist[0], dist[1]);
    const double r_ref = std::sqrt(dist[0] * dist[1]);
    const double max_wait = kAlignMaxS * fs;
    for (int s = 0; s < 2; ++s) {
        p.dly[s] = std::min((dist[s] - r_min) / kSoundSpeed * fs, max_wait);
        p.gain[s] = clampd(r_ref / dist[s], 0.5, 2.0);
        // Equal distances (to within a microsecond and a thousandth) leave the output channels untouched.
        const double wait = std::min((r_max - dist[s]) / kSoundSpeed * fs, max_wait);
        p.align_dly[s] = wait < 0.05 ? 0.0 : wait;
        const double quieter = std::max(0.25, dist[s] / r_max);
        p.align_gain[s] = quieter > 0.999 ? 1.0 : quieter;
    }
    p.half_span_deg = 0.5 * static_cast<double>(maximus_room::SpeakerSpanDeg(r));
    p.rev_ratio = 16.0 * kPi * r_ref * r_ref / (kRoomQ * (0.161 * p.volume / p.rt60));

    // Image sources across left, right, front, back, floor and ceiling; a reflection never precedes its direct sound.
    double energy = 0.0;
    p.n_img = 0;
    for (uint32_t s = 0; s < 2; ++s) {
        for (int k = 0; k < MAXIMUS_ROOM_SURFACES; ++k) {
            double img[3] = {spk[s][0], spk[s][1], spk[s][2]};
            const int axis = k >> 1;
            img[axis] = (k & 1) ? 2.0 * size[axis] - img[axis] : -img[axis];
            const double v[3] = {img[0] - lis[0], img[1] - lis[1], img[2] - lis[2]};
            const double d_img = std::max(std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), dist[s]);
            const double g = (r_ref / d_img) * std::sqrt(1.0 - alpha[k]);
            const double az = std::atan2(v[0], -v[1]) - yaw;
            const double elev = std::atan2(v[2], std::hypot(v[0], v[1]));
            const double lateral = std::asin(clampd(std::sin(az) * std::cos(elev), -1.0, 1.0));  // positive = right
            ImageTap& t = p.img[p.n_img++];
            t.ch = s;
            t.ear = std::abs(lateral) < deg2rad(8.0) ? 2u : (lateral > 0.0 ? 1u : 0u);
            t.itd = static_cast<uint32_t>(std::lround(itd_samples(fs, std::abs(lateral))));
            t.delay = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround((d_img - r_min) / kSoundSpeed * fs)));
            t.g = g;
            energy += g * g;
        }
    }
    p.er_energy = 0.5 * energy;
}

constexpr double   kApGain[4]   = {0.7, 0.7, 0.6, 0.6};
constexpr uint32_t kApLen48[4]  = {142, 107, 379, 277};
constexpr uint32_t kFdnLen48[8] = {743, 911, 1069, 1201, 1361, 1523, 1699, 1847};
constexpr double   kR8          = 0.35355339059327373;  // 1/sqrt(8)
constexpr double   kFdnIn[8]    = {+kR8, -kR8, +kR8, +kR8, -kR8, +kR8, -kR8, -kR8};
constexpr double   kFdnOutL[8]  = {+kR8, -kR8, +kR8, -kR8, +kR8, -kR8, +kR8, -kR8};
constexpr double   kFdnOutR[8]  = {+kR8, +kR8, -kR8, -kR8, +kR8, +kR8, -kR8, -kR8};

inline uint32_t scaled_len(uint32_t len48, double fs) noexcept {
    return std::max<uint32_t>(2u, static_cast<uint32_t>(std::lround(static_cast<double>(len48) * fs / 48000.0)));
}

// Virtual room: early reflections (pattern of a bank, crossfaded when it changes) + late reverb (4 all-pass
// diffusers, damped 8x8 Householder FDN).
struct Room {
    double fs = 48000.0;
    DelayLine line[2];
    Biquad hp[2];
    OnePole lp[2];
    FirstOrder shadow[2];
    TapBank bank[kBankCount];
    uint32_t max_delay = 0;            // longest delay the lines hold, in samples
    uint32_t bank_a = 0, bank_b = 0;   // in use, and fading in while bank_fading
    int32_t bank_next = -1;            // requested during a fade: latest request wins
    bool bank_fading = false;
    double fade_x = 0.0, fade_w = 0.0, fade_step = 0.0;

    DelayLine ap[4];
    uint32_t ap_len[4] = {};
    DelayLine fdn[8];
    uint32_t fdn_len[8] = {};
    double fdn_gain[8] = {};
    double fdn_z[8] = {};
    double damp = 0.0;
    double damp_hz = 7000.0;
    double late_norm = 0.0;
    double t60 = -1.0;
    bool late_running = false;

    // One reflection of a source on the channel ch: near ear after d samples, other ear itd samples later.
    void put(TapBank& b, uint32_t ch, uint32_t ear, uint32_t d, uint32_t itd, double g) const noexcept {
        const uint32_t other = 1u - ear;
        if (b.n_near[ear] < kBankTaps) b.near_taps[ear][b.n_near[ear]++] = Tap{ch, std::min(d, max_delay), g};
        if (b.n_far[other] < kBankTaps) b.far_taps[other][b.n_far[other]++] = Tap{ch, std::min(d + itd, max_delay), g};
    }

    void build_pattern(TapBank& b, const Reflection* refl, uint32_t count, uint32_t pre_delay_samples) const noexcept {
        b = TapBank{};
        double sum2 = 0.0;
        for (uint32_t i = 0; i < count; ++i) sum2 += std::pow(10.0, refl[i].db / 10.0);
        const double norm = 1.0 / std::sqrt(sum2);
        for (uint32_t ch = 0; ch < 2; ++ch) {
            for (uint32_t i = 0; i < count; ++i) {
                const Reflection& r = refl[i];
                const int side = (ch == 0) ? r.side : -r.side;  // the right input is the mirror
                const uint32_t ear = (side > 0) ? 0u : 1u;
                const uint32_t d = static_cast<uint32_t>(std::lround(r.ms * fs / 1000.0));
                const uint32_t itd = static_cast<uint32_t>(std::lround(itd_samples(fs, deg2rad(r.lat_deg))));
                const double g = std::pow(10.0, r.db / 20.0) * norm;
                put(b, ch, ear, d, itd, g);
            }
        }
        b.pre_delay = std::min(pre_delay_samples, max_delay);
    }

    // The reflections of the room of the user: image sources of the plan, at a common level (the plan sets the energy).
    void build_room(TapBank& b, const RoomPlan& p) const noexcept {
        b = TapBank{};
        const double norm = 1.0 / std::sqrt(p.er_energy);
        for (uint32_t i = 0; i < p.n_img; ++i) {
            const ImageTap& t = p.img[i];
            const double g = t.g * norm;
            if (t.ear > 1u) {
                const Tap tap{t.ch, std::min(t.delay, max_delay), g * 0.7071067811865476};
                for (uint32_t e = 0; e < 2; ++e)
                    if (b.n_near[e] < kBankTaps) b.near_taps[e][b.n_near[e]++] = tap;
            } else {
                put(b, t.ch, t.ear, t.delay, t.itd, g);
            }
        }
        b.pre_delay = std::min(static_cast<uint32_t>(std::lround(p.pre_ms * fs / 1000.0)), max_delay);
    }

    void init(double sr) {
        fs = sr;
        const uint32_t room_len = static_cast<uint32_t>(std::ceil(0.42 * fs)) + 4u;
        for (int c = 0; c < 2; ++c) {
            line[c].init(room_len);
            hp[c].highpass(fs, 200.0, 0.7071);
            lp[c].set(fs, 6500.0);
            shadow[c] = head_shadow(fs, 0.35);
        }
        max_delay = room_len;
        fade_step = 1.0 / (0.055 * fs);

        build_pattern(bank[0], kReflections, 8u, static_cast<uint32_t>(std::lround(0.010 * fs)));
        for (uint32_t v = 0; v < MAXIMUS_AMBIENCE_MY_ROOM - MAXIMUS_AMBIENCE_CATHEDRAL; ++v) {
            const Venue& venue = kVenues[v];
            build_pattern(bank[1u + v], venue.refl, venue.count,
                          static_cast<uint32_t>(std::lround(venue.pre_ms * fs / 1000.0)));
        }
        for (uint32_t b = kBankUser; b < kBankCount; ++b) bank[b] = bank[0];

        for (int i = 0; i < 4; ++i) { ap_len[i] = scaled_len(kApLen48[i], fs); ap[i].init(ap_len[i]); }
        for (int i = 0; i < 8; ++i) { fdn_len[i] = scaled_len(kFdnLen48[i], fs); fdn[i].init(fdn_len[i]); }
        damp = std::exp(-kTwoPi * 7000.0 / fs);
    }

    // Reflection patterns change by a crossfade, never by an edit of a bank in use.
    void snap_bank(uint32_t id) noexcept {
        bank_a = bank_b = id;
        bank_next = -1;
        bank_fading = false;
        fade_x = fade_w = 0.0;
    }
    void select_bank(uint32_t id) noexcept {
        if (bank_fading) { bank_next = static_cast<int32_t>(id); return; }
        bank_next = -1;
        if (id == bank_a) return;
        bank_b = id;
        bank_fading = true;
        fade_x = fade_w = 0.0;
    }
    // A bank of the user's room that neither the running pattern nor the one fading in uses.
    uint32_t spare_user_bank() const noexcept {
        for (uint32_t b = kBankUser; b < kBankCount; ++b)
            if (b != bank_a && !(bank_fading && b == bank_b)) return b;
        return kBankCount;
    }
    void set_damping(double hz) noexcept {
        damp_hz = clampd(hz, 500.0, 0.45 * fs);
        damp = std::exp(-kTwoPi * damp_hz / fs);
    }

    void reset_late() noexcept {
        for (DelayLine& a : ap) a.reset();
        for (DelayLine& f : fdn) f.reset();
        for (double& z : fdn_z) z = 0.0;
    }
    void reset() noexcept {
        for (int c = 0; c < 2; ++c) { line[c].reset(); hp[c].reset(); lp[c].reset(); shadow[c].reset(); }
        reset_late();
    }

    // Loop gains for a given RT60; late_norm brings the tail energy back to that of the input.
    void set_t60(double T) noexcept {
        t60 = T;
        double sum_len = 0.0;
        for (int i = 0; i < 8; ++i) {
            fdn_gain[i] = std::pow(10.0, -3.0 * static_cast<double>(fdn_len[i]) / (fs * T));
            sum_len += static_cast<double>(fdn_len[i]);
        }
        late_norm = std::sqrt(13.8 * sum_len / (fs * T));
    }

    inline void push(double l, double r) noexcept {
        line[0].push(lp[0].process(hp[0].process(l)));
        line[1].push(lp[1].process(hp[1].process(r)));
        if (bank_fading) {
            fade_x += fade_step;
            if (fade_x < 1.0) {
                fade_w = fade_x * fade_x * (3.0 - 2.0 * fade_x);
            } else {
                bank_a = bank_b;
                bank_fading = false;
                fade_x = fade_w = 0.0;
                if (bank_next >= 0) {
                    const uint32_t id = static_cast<uint32_t>(bank_next);
                    bank_next = -1;
                    select_bank(id);
                }
            }
        }
    }
    inline double sum_taps(const Tap* taps, uint32_t n) const noexcept {
        double s = 0.0;
        for (uint32_t i = 0; i < n; ++i) s += taps[i].g * line[taps[i].ch].tap(taps[i].d);
        return s;
    }
    inline double near_sum(int ear) const noexcept {
        const TapBank& a = bank[bank_a];
        const double sa = sum_taps(a.near_taps[ear], a.n_near[ear]);
        if (!bank_fading) return sa;
        const TapBank& b = bank[bank_b];
        return sa + fade_w * (sum_taps(b.near_taps[ear], b.n_near[ear]) - sa);
    }
    inline double far_sum(int ear) const noexcept {
        const TapBank& a = bank[bank_a];
        const double sa = sum_taps(a.far_taps[ear], a.n_far[ear]);
        if (!bank_fading) return sa;
        const TapBank& b = bank[bank_b];
        return sa + fade_w * (sum_taps(b.far_taps[ear], b.n_far[ear]) - sa);
    }
    inline double late_input() const noexcept {
        const uint32_t pa = bank[bank_a].pre_delay;
        const double va = 0.5 * (line[0].tap(pa) + line[1].tap(pa));
        if (!bank_fading) return va;
        const uint32_t pb = bank[bank_b].pre_delay;
        return va + fade_w * (0.5 * (line[0].tap(pb) + line[1].tap(pb)) - va);
    }

    inline void late(double& out_l, double& out_r) noexcept {
        double v = late_input();
        for (int i = 0; i < 4; ++i) {
            const double vd = ap[i].tap(ap_len[i] - 1u);
            const double u = v + kApGain[i] * vd;
            ap[i].push(u);
            v = vd - kApGain[i] * u;
        }
        double o[8];
        double sum = 0.0;
        for (int i = 0; i < 8; ++i) {
            const double raw = fdn[i].tap(fdn_len[i] - 1u);
            fdn_z[i] = raw + damp * (fdn_z[i] - raw);
            o[i] = fdn_z[i] * fdn_gain[i];
            sum += o[i];
        }
        const double h = 0.25 * sum;
        double sl = 0.0, sr = 0.0;
        for (int i = 0; i < 8; ++i) {
            fdn[i].push(kFdnIn[i] * v + (o[i] - h));
            sl += kFdnOutL[i] * o[i];
            sr += kFdnOutR[i] * o[i];
        }
        out_l = sl * late_norm;
        out_r = sr * late_norm;
    }
};

// Virtual bass: harmonics 2 to 5 (Chebyshev polynomials of the input normalized by its envelope, so
// proportional to the bass level) rendered at 120-800 Hz, to suggest a fundamental small speakers cannot play.
struct VirtualBass {
    Biquad lp_a, lp_b, hp_in, hp_out, lp_out;
    double env = 0.0;
    double env_a = 0.0;

    void init(double fs) noexcept {
        lp_a.lowpass(fs, 150.0, 0.5412);
        lp_b.lowpass(fs, 150.0, 1.3066);
        hp_in.highpass(fs, 30.0, 0.7071);
        hp_out.highpass(fs, 120.0, 0.7071);
        lp_out.lowpass(fs, 800.0, 0.7071);
        env_a = 1.0 - std::exp(-1.0 / (0.030 * fs));
    }
    void reset() noexcept {
        lp_a.reset(); lp_b.reset(); hp_in.reset(); hp_out.reset(); lp_out.reset();
        env = 0.0;
    }
    inline double process(double m) noexcept {
        const double b = hp_in.process(lp_b.process(lp_a.process(m)));
        env += env_a * (b * b - env);
        const double e = std::sqrt(2.0 * env);
        const double u = clampd(b / std::max(e, 1e-5), -1.0, 1.0);
        const double t2 = 2.0 * u * u - 1.0;
        const double t3 = 2.0 * u * t2 - u;
        const double t4 = 2.0 * u * t3 - t2;
        const double t5 = 2.0 * u * t4 - t3;
        const double h = e * (0.50 * t2 + 0.45 * t3 + 0.35 * t4 + 0.25 * t5);
        return lp_out.process(hp_out.process(h));
    }
};

// K-weighting (ITU-R BS.1770) to measure loudness.
struct KWeight {
    Biquad shelf, hp;
    void init(double fs) noexcept {
        shelf.high_shelf(fs, 1681.974450955533, 0.7071752369554196, 3.999843853973347);
        hp.highpass(fs, 38.13547087602444, 0.5003270373238773);
    }
    void reset() noexcept { shelf.reset(); hp.reset(); }
    inline double process(double x) noexcept { return hp.process(shelf.process(x)); }
};

struct Ramp {
    double v = 0.0, step = 0.0;
    void retarget(double target, uint32_t frames) noexcept { step = (target - v) / static_cast<double>(frames); }
    void snap(double target) noexcept { v = target; step = 0.0; }
    inline double next() noexcept { v += step; return v; }
};

// Night compressor: 10 ms RMS, -30 dB threshold, 3:1, 6 dB knee, makeup up to +6 dB
// for quiet passages; 5 ms attack, 150 ms release, gain updated every 8 samples.
struct NightComp {
    double rms_a = 0.0, rms2 = 0.0;
    double att = 0.0, rel = 0.0;
    double gdb = 0.0;
    double g = 1.0, step = 0.0;
    uint32_t cnt = 0;

    void init(double fs) noexcept {
        rms_a = 1.0 - std::exp(-1.0 / (0.010 * fs));
        att = 1.0 - std::exp(-8.0 / (0.005 * fs));
        rel = 1.0 - std::exp(-8.0 / (0.150 * fs));
        reset();
    }
    void reset() noexcept { rms2 = 0.0; gdb = 0.0; g = 1.0; step = 0.0; cnt = 0; }

    static double gain_db(double lvl) noexcept {
        constexpr double T = -30.0, R = 3.0, Wk = 6.0;
        const double over = lvl - T;
        double gc = 0.0;
        if (2.0 * over > Wk) {
            gc = (1.0 / R - 1.0) * over;
        } else if (2.0 * over >= -Wk) {
            const double t = over + 0.5 * Wk;
            gc = (1.0 / R - 1.0) * t * t / (2.0 * Wk);
        }
        return gc + 6.0 * clampd((lvl + 65.0) / 15.0, 0.0, 1.0);
    }
    inline double process(double l, double r) noexcept {
        rms2 += rms_a * (0.5 * (l * l + r * r) - rms2);
        if (cnt == 0) {
            const double lvl = 10.0 * std::log10(std::max(rms2, 1e-12));
            const double tgt = gain_db(lvl);
            gdb += (tgt < gdb ? att : rel) * (tgt - gdb);
            step = (std::pow(10.0, gdb / 20.0) - g) / 8.0;
            cnt = 8;
        }
        --cnt;
        g += step;
        return g;
    }
};

// 1 ms lookahead limiter: sliding minimum of the required gain (sample peaks and inter-sample peaks
// estimated by a 4x polyphase FIR), 80 ms release, then a moving average. The signal is delayed by
// L + 17 frames to align the lookahead with the FIR detection. The gain is shared by all channels (image and balance).
struct Limiter {
    static constexpr uint32_t kRing = 256;
    static constexpr uint32_t kMask = kRing - 1u;
    static constexpr uint32_t kTruePeakTaps = 32;
    static constexpr uint32_t kTruePeakPhases = 3;
    static constexpr uint32_t kTruePeakPast = 15;
    static constexpr uint32_t kTruePeakLookahead = 17;
    uint32_t L = 48;
    uint32_t W = 49;
    double ceil_lin = 0.891;
    double rel = 0.0;
    std::vector<std::array<float, kRing>> hist;
    std::array<std::array<double, kTruePeakTaps>, kTruePeakPhases> true_peak_coeffs{};
    std::array<double, kRing> dq_v{};
    std::array<uint32_t, kRing> dq_i{};
    std::array<double, kRing> box{};
    uint32_t n = 0;
    uint32_t dq_h = 0, dq_t = 0;
    uint32_t box_i = 0;
    uint32_t since_sum = 0;
    double r = 1.0;
    double box_sum = 0.0;

    void init(double fs, double tp_db, uint32_t channels) {
        L = static_cast<uint32_t>(clampd(std::round(0.001 * fs), 16.0, 192.0));
        W = L + 1u;
        if (!std::isfinite(tp_db)) tp_db = -1.0;
        ceil_lin = std::pow(10.0, clampd(tp_db, -12.0, -0.1) / 20.0);
        rel = 1.0 - std::exp(-1.0 / (0.08 * fs));
        hist.assign(std::max(channels, 2u), {});
        constexpr double phases[kTruePeakPhases] = {0.25, 0.5, 0.75};
        constexpr double pi = 3.14159265358979323846;
        for (uint32_t phase = 0; phase < kTruePeakPhases; ++phase) {
            double sum = 0.0;
            for (uint32_t tap = 0; tap < kTruePeakTaps; ++tap) {
                const double x = static_cast<double>(tap) - kTruePeakPast - phases[phase];
                const double sinc = std::abs(x) < 1e-12 ? 1.0 : std::sin(pi * x) / (pi * x);
                const double window = 0.42 + 0.5 * std::cos(pi * x / 16.0) + 0.08 * std::cos(pi * x / 8.0);
                true_peak_coeffs[phase][tap] = sinc * window;
                sum += true_peak_coeffs[phase][tap];
            }
            for (double& coefficient : true_peak_coeffs[phase]) coefficient /= sum;
        }
        reset();
    }
    void reset() noexcept {
        for (auto& h : hist) h.fill(0.0f);
        dq_h = 0; dq_t = 0; n = 0; box_i = 0; since_sum = 0;
        r = 1.0;
        box.fill(1.0);
        box_sum = static_cast<double>(L);
    }
    inline double peak_of(const std::array<float, kRing>& h) const noexcept {
        const uint32_t interval = (n - kTruePeakLookahead) & kMask;
        double peak = std::max(std::abs(static_cast<double>(h[interval])),
                               std::abs(static_cast<double>(h[(interval + 1u) & kMask])));
        for (uint32_t phase = 0; phase < kTruePeakPhases; ++phase) {
            double sample = 0.0;
            for (uint32_t tap = 0; tap < kTruePeakTaps; ++tap) {
                const uint32_t index = (interval - kTruePeakPast + tap) & kMask;
                sample += static_cast<double>(h[index]) * true_peak_coeffs[phase][tap];
            }
            peak = std::max(peak, std::abs(sample));
        }
        return peak;
    }
    inline double gain(double p) noexcept {
        const double g_req = p > ceil_lin ? ceil_lin / p : 1.0;
        while (dq_t != dq_h && dq_v[(dq_t - 1u) & kMask] >= g_req) --dq_t;
        dq_v[dq_t & kMask] = g_req;
        dq_i[dq_t & kMask] = n;
        ++dq_t;
        while (n - dq_i[dq_h & kMask] >= W) ++dq_h;
        const double m = dq_v[dq_h & kMask];
        r = (m < r) ? m : r + rel * (m - r);
        box_sum += r - box[box_i];
        box[box_i] = r;
        if (++box_i >= L) box_i = 0;
        if (++since_sum >= 65536u) {
            since_sum = 0;
            double s = 0.0;
            for (uint32_t i = 0; i < L; ++i) s += box[i];
            box_sum = s;
        }
        return std::min(m, box_sum / static_cast<double>(L));
    }
    inline void process(double& io_l, double& io_r) noexcept {
        auto& hl = hist[0];
        auto& hr = hist[1];
        hl[n & kMask] = static_cast<float>(io_l);
        hr[n & kMask] = static_cast<float>(io_r);
        const double g = gain(std::max(peak_of(hl), peak_of(hr)));
        const uint32_t d = (n - (L + kTruePeakLookahead)) & kMask;
        io_l = clampd(static_cast<double>(hl[d]) * g, -ceil_lin, ceil_lin);
        io_r = clampd(static_cast<double>(hr[d]) * g, -ceil_lin, ceil_lin);
        ++n;
    }
    inline void process(double* io, uint32_t channels) noexcept {
        double p = 0.0;
        for (uint32_t c = 0; c < channels; ++c) {
            hist[c][n & kMask] = static_cast<float>(io[c]);
            p = std::max(p, peak_of(hist[c]));
        }
        const double g = gain(p);
        const uint32_t d = (n - (L + kTruePeakLookahead)) & kMask;
        for (uint32_t c = 0; c < channels; ++c)
            io[c] = clampd(static_cast<double>(hist[c][d]) * g, -ceil_lin, ceil_lin);
        ++n;
    }
};

inline uint32_t sanitize_mode(uint32_t m) noexcept { return m < MAXIMUS_OUTPUT_COUNT ? m : 1u; }
inline uint32_t sanitize_profile(uint32_t p) noexcept { return p < MAXIMUS_PROFILE_COUNT ? p : 0u; }
inline float finite_or(float x, float fallback) noexcept { return std::isfinite(x) ? x : fallback; }

}

struct MaximusEngine {
    MaximusConfig cfg{};
    double fs = 48000.0;
    double qpc_to_us = 1.0;

    // Host commands, read at the start of each block.
    std::atomic<uint32_t> active_output_mode{1u};
    std::atomic<uint32_t> active_profile{0u};
    std::atomic<uint32_t> spatial_enabled{1u};
    MaximusSoundSettings sound = maximus_eq::defaults;
    MaximusParametricEq peq_cfg = maximus_peq::off;
    // Output options (balance, loudness, mono, swap) apply from the first call to maximus_set_output_options; until then
    // the ceiling given at creation stays in force.
    MaximusOutputOptions output_cfg = maximus_output::defaults;
    bool output_cfg_set = false;
    std::atomic<float> head_yaw_rad{0.0f};
    std::atomic<float> head_pitch_rad{0.0f};
    std::atomic<float> pose_uncertainty{0.1f};
    std::atomic<float> real_room_rt60{0.35f};
    std::atomic<float> room_uncertainty{0.12f};

    // Telemetry, written at the end of each block.
    std::atomic<uint64_t> tel_blocks{0u};
    std::atomic<float> tel_width{1.0f};
    std::atomic<float> tel_ext{0.0f};
    std::atomic<float> tel_dlg{1.0f};
    std::atomic<float> tel_flock{110.0f};
    std::atomic<float> tel_safe_blend{0.0f};
    std::atomic<float> tel_dose{0.0f};
    std::atomic<float> tel_cb_us{0.0f};
    std::atomic<uint32_t> tel_watchdogs{0u};

    Preset cur{};
    Preset tgt{};
    uint32_t mode = 1;
    uint32_t topo = 1;
    bool primed = false;
    bool fading = false;
    double w_mode[kTopologyCount] = {0.0, 1.0, 0.0, 0.0};  // renderer weights (30 ms fade)
    bool topo_on[kTopologyCount] = {false, false, false, false};
    // Spatial sound: 1 = full Maximus chain, 0 = bypassed (preamp, pitch, EQ and limiter stay active).
    double w_spatial = 1.0;
    bool spatial_target = true, spatial_running = true, spatial_fading = false, agc_block = true;
    double fade_step = 0.0;
    double room_scale = 0.8;
    double room_scale_tgt = 0.8;
    Ramp r_width, r_er, r_rev, r_vbass, r_night, r_agc;
    Ramp r_side{1.0, 0.0}, r_lap{0.0, 0.0}, r_alg[2]{{1.0, 0.0}, {1.0, 0.0}};

    // Functions of the output modes 3 to 7: each stage runs only while the mode needs it (flags set per block).
    Biquad eq_anchor_s;                 // soundbar: dip of the side channel in the speech band
    double anchor_applied = -1.0;
    Biquad lap_hp;                      // laptop: high-pass of the mono part
    Biquad cabin[2][3];                 // car: smoothing of the cabin response
    double cabin_applied = -1.0;
    DelayLine align_line[2];            // car: time alignment of the output channels
    double align_d[2] = {0.0, 0.0}, align_dt[2] = {0.0, 0.0};
    bool st_anchor = false, st_lap = false, st_mono = false, st_align = false, st_cabin = false;
    // Crossfeed renderer (topology 3): low-passed, delayed and attenuated opposite channel, no HRTF.
    OnePole xf_lp[2];
    DelayLine xf_line[2];
    FirstOrder xf_shadow[2];
    OnePole xf_late_lp;
    double xf_delay = 12.0;

    // M/S equalization. The side bass is locked with a Linkwitz-Riley pair: 4th-order high-pass on S and
    // matching 2nd-order all-pass on M, so the S/M ratio stays real and positive (r^4 / (1 + r^4)):
    // below f_lock a source on the left loses its width without ever flipping to the right.
    Biquad eq_ls, eq_dlg, eq_pres_m, eq_pres_s, eq_side_hp, eq_side_hp2, eq_mid_ap;
    double eq_ls_hz = -1.0, eq_ls_db = 1e9, eq_dlg_db = 1e9, eq_pres_db = 1e9, eq_flock = -1.0;

    Room room;
    VirtualBass vbass;
    KWeight kw_in[2];
    KWeight kw_out[2];
    NightComp night;
    UserEq user_eq;
    maximus_dsp::ParametricEq peq;
    maximus_dsp::OutputStage output_stage;
    ToneStage tone;
    maximus_dsp::EffectRack fx;
    Limiter limiter;

    // One preamp/effects/EQ strip per channel pair (multichannel); pair 0 uses tone, fx and user_eq.
    bool multi = false;
    uint32_t channels = 2;
    uint32_t pair_count = 1;
    maximus_dsp::ChannelPair pairs[MAXIMUS_MAX_CHANNELS]{};
    std::vector<maximus_dsp::ChannelStrip> strips;
    ToneStage* pair_tone[MAXIMUS_MAX_CHANNELS]{};
    maximus_dsp::EffectRack* pair_fx[MAXIMUS_MAX_CHANNELS]{};
    UserEq* pair_eq[MAXIMUS_MAX_CHANNELS]{};
    maximus_dsp::ParametricEq* pair_peq[MAXIMUS_MAX_CHANNELS]{};
    maximus_dsp::OutputStage* pair_output[MAXIMUS_MAX_CHANNELS]{};

    FirstOrder bin_inv[2];
    FirstOrder bin_q[2];
    FirstOrder bin_hs[2][2];
    DelayLine bin_line[2];
    double bin_d_nom[2] = {12.5, 12.5};
    double bin_delay[2][2] = {};
    double bin_delay_tgt[2][2] = {};
    double bin_delay_step[2][2] = {};
    double yaw_s = 0.0;
    double yaw_applied = 1e9;
    double elevation_s = 0.0, elevation_applied = 1e9;
    Biquad pinna[2];
    bool use_pinna = false;
    OnePole late_side_lp;

    OnePole spk_side_lp;

    Biquad xtc_eq;
    double xtc_gain_db = 0.0;
    double xtc_applied_deg = -1.0;
    double xtc_span_applied = kLaptopHalfSpan;  // real half-span of the speakers the bell was computed for, degrees

    // Room of the user (ambience MY_ROOM): published by any thread (sequence lock), read once per block.
    static constexpr uint32_t kRoomWords = sizeof(MaximusRoom) / sizeof(uint32_t);
    static_assert(sizeof(MaximusRoom) == kRoomWords * sizeof(uint32_t), "MaximusRoom is made of 32-bit words");
    std::atomic<uint32_t> room_seq{0u};
    std::atomic<uint32_t> room_words[kRoomWords];
    uint32_t room_seen = 0;
    MaximusRoom room_cfg{};
    RoomPlan plan;                      // derived from room_cfg
    RoomPlan plan_ref;                  // the default room, reference of the levels
    uint32_t user_bank = kBankCount;    // bank that holds the reflections of plan
    bool room_dirty = false;            // room_cfg is newer than plan
    static constexpr uint32_t kRoomLayoutWords = sizeof(MaximusRoomLayout) / sizeof(uint32_t);
    static_assert(sizeof(MaximusRoomLayout) == kRoomLayoutWords * sizeof(uint32_t), "MaximusRoomLayout is made of 32-bit words");
    std::atomic<uint32_t> room_layout_seq{0u};
    std::atomic<uint32_t> room_layout_words[kRoomLayoutWords];
    uint32_t room_layout_seen = 0;
    MaximusRoomLayout room_layout_cfg{};
    // Speaker geometry the renderers use: glides to the plan while MY_ROOM is selected and returns to the original
    // values (exactly) afterwards; geo_rest = original values, nothing to compute.
    bool geo_rest = true;
    double spk_az[2] = {deg2rad(kVirtualDeg), -deg2rad(kVirtualDeg)};  // virtual speakers, positive = left, rad
    double spk_el = 0.0;
    double spk_dly[2] = {0.0, 0.0};
    double spk_gain[2] = {1.0, 1.0};
    double span_half = kLaptopHalfSpan; // real speakers seen from the listener, degrees
    bool bin_geo_dirty = false, bin_gain_on = false, align_room = false;
    Ramp r_bg[2]{{1.0, 0.0}, {1.0, 0.0}};

    double ef = 0.0, es = 0.0, ef_att = 0.0, ef_rel = 0.0, es_a = 0.0;
    bool stats_primed = false;
    double st_ll = 0.0, st_rr = 0.0, st_lr = 0.0, st_m2 = 0.0, st_s2 = 0.0;
    double width_cap = 4.0;
    bool agc_primed = false;
    double agc_in = 0.0, agc_out = 0.0, agc_gain = 1.0;

    uint32_t safe_hold_blocks = 0;
    double safe_blend = 0.0;
    double dose = 0.0;
    uint64_t block_counter = 0;

    static int64_t now_ticks() noexcept {
#if defined(_WIN32)
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return t.QuadPart;
#else
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
    }

    static void smooth(Preset& c, const Preset& t, double k) noexcept {
        c.width    += k * (t.width - c.width);
        c.f_lock   += k * (t.f_lock - c.f_lock);
        c.xtc_deg  += k * (t.xtc_deg - c.xtc_deg);
        c.er_db    += k * (t.er_db - c.er_db);
        c.rev_db   += k * (t.rev_db - c.rev_db);
        c.rt_scale += k * (t.rt_scale - c.rt_scale);
        c.ls_hz    += k * (t.ls_hz - c.ls_hz);
        c.ls_db    += k * (t.ls_db - c.ls_db);
        c.dlg_db   += k * (t.dlg_db - c.dlg_db);
        c.pres_db  += k * (t.pres_db - c.pres_db);
        c.vbass    += k * (t.vbass - c.vbass);
        c.night    += k * (t.night - c.night);
        // Amounts settle exactly on their target, so an inactive stage is really off (mono: S exactly 0).
        const auto settle = [k](double& cv, double tv, double eps) noexcept {
            if (std::abs(tv - cv) < eps) cv = tv; else cv += k * (tv - cv);
        };
        settle(c.mono, t.mono, 1e-4);
        settle(c.lap, t.lap, 1e-4);
        settle(c.car, t.car, 1e-4);
        settle(c.sbd, t.sbd, 1e-4);
        settle(c.damp_hz, t.damp_hz, 0.5);
    }

    // May throw std::bad_alloc (delay lines): only called from maximus_create.
    void init_dsp() {
        fs = (cfg.sample_rate >= 8000u && cfg.sample_rate <= 768000u) ? static_cast<double>(cfg.sample_rate) : 48000.0;
        room.init(fs);
        vbass.init(fs);
        for (int c = 0; c < 2; ++c) { kw_in[c].init(fs); kw_out[c].init(fs); }
        night.init(fs);
        tone.init(fs);
        fx.init(fs);
        channels = cfg.channels ? cfg.channels : 2u;
        multi = !(channels == 2u && (cfg.channel_mask == 0u || cfg.channel_mask == 0x3u));
        pair_count = maximus_dsp::pair_channels(channels, cfg.channel_mask, pairs);
        strips.resize(multi ? pair_count - 1u : 0u);
        for (uint32_t i = 0; i < pair_count; ++i) {
            if (i == 0u) {
                pair_tone[0] = &tone;
                pair_fx[0] = &fx;
                pair_eq[0] = &user_eq;
                pair_peq[0] = &peq;
                pair_output[0] = &output_stage;
                continue;
            }
            auto& strip = strips[i - 1u];
            strip.init(fs);
            pair_tone[i] = &strip.tone;
            pair_fx[i] = &strip.fx;
            pair_eq[i] = &strip.eq;
            pair_peq[i] = &strip.peq;
            pair_output[i] = &strip.output;
        }
        limiter.init(fs, static_cast<double>(cfg.true_peak_limit_db), channels);

        const uint32_t itd_max = static_cast<uint32_t>(std::ceil(itd_samples(fs, kPi / 2.0))) + 8u;
        // The room of the user also delays the farther speaker (up to kAlignMaxS).
        const uint32_t bin_len = itd_max + static_cast<uint32_t>(std::ceil(kAlignMaxS * fs)) + 8u;
        FirstOrder hn, hf;
        speaker_pair_shadows(fs, kVirtualDeg, hn, hf);
        for (int c = 0; c < 2; ++c) {
            bin_line[c].init(bin_len);
            bin_inv[c] = fo_inverse(hn);
            bin_q[c] = fo_ratio(hf, hn);
            bin_d_nom[c] = itd_samples(fs, deg2rad(kVirtualDeg));
        }
        late_side_lp.set(fs, 400.0);
        spk_side_lp.set(fs, 500.0);

        xf_delay = itd_samples(fs, deg2rad(kVirtualDeg));
        for (int c = 0; c < 2; ++c) {
            xf_line[c].init(static_cast<uint32_t>(std::ceil(xf_delay)) + 8u);
            xf_lp[c].set(fs, 700.0);
            xf_shadow[c] = head_shadow(fs, 0.35);
            align_line[c].init(static_cast<uint32_t>(std::ceil(0.012 * fs)) + 8u);
        }
        xf_late_lp.set(fs, 400.0);
        lap_hp.highpass(fs, 100.0, 0.7071);

        ef_att = 1.0 - std::exp(-1.0 / (0.001 * fs));
        ef_rel = 1.0 - std::exp(-1.0 / (0.050 * fs));
        es_a = 1.0 - std::exp(-1.0 / (0.400 * fs));
        fade_step = 1.0 / (0.030 * fs);

        update_xtc(kPresets[2][sanitize_profile(active_profile.load(std::memory_order_relaxed))].xtc_deg);

        // The default room is the room of the user until the host sets another one.
        const MaximusRoom def = maximus_room::Default();
        room_cfg = def;
        plan_room(def, fs, plan_ref);
        plan = plan_ref;
        plan.calibrate(plan_ref);
        room.build_room(room.bank[kBankUser], plan);
        user_bank = kBankUser;
        publish_room(def);
        room_seen = room_seq.load(std::memory_order_relaxed);
        room_layout_cfg = maximus_room_layout::Default(def);
        publish_room_layout(room_layout_cfg);
        room_layout_seen = room_layout_seq.load(std::memory_order_relaxed);
        primed = false;
    }

    // Any thread: sequence lock, so that the audio thread never sees a half-written room.
    void publish_room(const MaximusRoom& r) noexcept {
        uint32_t w[kRoomWords];
        std::memcpy(w, &r, sizeof(w));
        uint32_t s = room_seq.load(std::memory_order_relaxed);
        while ((s & 1u) != 0u || !room_seq.compare_exchange_weak(s, s + 1u, std::memory_order_relaxed)) {
            if ((s & 1u) != 0u) s = room_seq.load(std::memory_order_relaxed);  // another writer is inside
        }
        std::atomic_thread_fence(std::memory_order_release);
        for (uint32_t i = 0; i < kRoomWords; ++i) room_words[i].store(w[i], std::memory_order_relaxed);
        room_seq.store(s + 2u, std::memory_order_release);
    }

    // Audio thread: takes a new room when one was published and is not being written; else tries again next block.
    void load_room() noexcept {
        const uint32_t s = room_seq.load(std::memory_order_acquire);
        if (s == room_seen || (s & 1u) != 0u) return;
        uint32_t w[kRoomWords];
        for (uint32_t i = 0; i < kRoomWords; ++i) w[i] = room_words[i].load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (room_seq.load(std::memory_order_relaxed) != s) return;
        std::memcpy(&room_cfg, w, sizeof(w));
        room_seen = s;
        room_dirty = true;
    }

    void publish_room_layout(const MaximusRoomLayout& layout) noexcept {
        uint32_t words[kRoomLayoutWords];
        std::memcpy(words, &layout, sizeof(words));
        uint32_t sequence = room_layout_seq.load(std::memory_order_relaxed);
        while ((sequence & 1u) != 0u ||
               !room_layout_seq.compare_exchange_weak(sequence, sequence + 1u, std::memory_order_relaxed)) {
            if ((sequence & 1u) != 0u) sequence = room_layout_seq.load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_release);
        for (uint32_t i = 0; i < kRoomLayoutWords; ++i) room_layout_words[i].store(words[i], std::memory_order_relaxed);
        room_layout_seq.store(sequence + 2u, std::memory_order_release);
    }

    void load_room_layout() noexcept {
        const uint32_t sequence = room_layout_seq.load(std::memory_order_acquire);
        if (sequence == room_layout_seen || (sequence & 1u) != 0u) return;
        uint32_t words[kRoomLayoutWords];
        for (uint32_t i = 0; i < kRoomLayoutWords; ++i) words[i] = room_layout_words[i].load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (room_layout_seq.load(std::memory_order_relaxed) != sequence) return;
        MaximusRoomLayout layout{};
        std::memcpy(&layout, words, sizeof(words));
        room_layout_seen = sequence;
        if (!maximus_room_layout::ValidShape(layout) || layout.speaker_count < 2 ||
            !maximus_room::Inside(room_cfg, layout.speaker_m[0]) || !maximus_room::Inside(room_cfg, layout.speaker_m[1])) return;
        std::memcpy(room_cfg.speaker_m[0], layout.speaker_m[0], sizeof(room_cfg.speaker_m[0]));
        std::memcpy(room_cfg.speaker_m[1], layout.speaker_m[1], sizeof(room_cfg.speaker_m[1]));
        room_dirty = true;
    }

    // The plan and the reflections of room_cfg, into a bank no one reads (audio thread; false = no such bank now).
    bool rebuild_room(bool first) noexcept {
        const uint32_t slot = first ? kBankUser : room.spare_user_bank();
        if (slot >= kBankCount) return false;
        plan_room(room_cfg, fs, plan);
        plan.calibrate(plan_ref);
        room.build_room(room.bank[slot], plan);
        user_bank = slot;
        room_dirty = false;
        return true;
    }

    // While My room plays, the virtual speakers glide to the geometry of the room; afterwards they glide back and
    // settle exactly on the original values, so every other ambience renders as if no room had ever been set.
    void follow_room_geometry(bool user_room, bool first, uint32_t frames) noexcept {
        if (!user_room && geo_rest) {
            bin_gain_on = false;
            return;
        }
        const double v0 = deg2rad(kVirtualDeg);
        const double t_az[2] = {user_room ? plan.az[0] : v0, user_room ? plan.az[1] : -v0};
        const double t_dly[2] = {user_room ? plan.dly[0] : 0.0, user_room ? plan.dly[1] : 0.0};
        const double t_gain[2] = {user_room ? plan.gain[0] : 1.0, user_room ? plan.gain[1] : 1.0};
        const double t_el = user_room ? plan.el : 0.0;
        const double t_span = user_room ? plan.half_span_deg : kLaptopHalfSpan;
        const double nf = static_cast<double>(frames);
        const double k = block_coef(nf, 0.15, fs);
        const double unlimited = 1e9;
        // Arrival times change slowly: a fast change of a delay line would bend the pitch.
        const double dly_step = nf * 2.0 * kAlignSlew;
        bool settled = true, geo_moved = false;
        const auto glide = [&](double& v, double t, double eps, double max_step, bool& moved) noexcept {
            const double before = v;
            if (first || std::abs(t - v) < eps) v = t;
            else v += clampd(k * (t - v), -max_step, max_step);
            if (v != t) settled = false;
            if (v != before) moved = true;
        };
        bool ignored = false;
        for (int s = 0; s < 2; ++s) {
            glide(spk_az[s], t_az[s], 1e-5, unlimited, geo_moved);
            glide(spk_dly[s], t_dly[s], 0.02, dly_step, geo_moved);
            glide(spk_gain[s], t_gain[s], 1e-4, unlimited, ignored);
        }
        glide(spk_el, t_el, 1e-5, unlimited, geo_moved);
        glide(span_half, t_span, 0.01, unlimited, ignored);
        geo_rest = !user_room && settled;
        if (geo_moved) bin_geo_dirty = true;
        bin_gain_on = !geo_rest;
        for (int s = 0; s < 2; ++s) {
            if (!bin_gain_on || first) r_bg[s].snap(spk_gain[s]);
            else r_bg[s].retarget(spk_gain[s], frames);
        }
    }

    void snap_binaural_delays() noexcept {
        for (int s = 0; s < 2; ++s) {
            for (int e = 0; e < 2; ++e) {
                bin_delay[s][e] = bin_delay_tgt[s][e];
                bin_delay_step[s][e] = 0.0;
            }
        }
    }
    void reset_binaural() noexcept {
        for (int c = 0; c < 2; ++c) {
            bin_inv[c].reset();
            bin_q[c].reset();
            bin_line[c].reset();
            bin_hs[c][0].reset();
            bin_hs[c][1].reset();
            pinna[c].reset();
        }
        late_side_lp.reset();
        snap_binaural_delays();
    }
    void reset_speakers() noexcept { spk_side_lp.reset(); }
    void reset_transaural() noexcept { xtc_eq.reset(); }
    void reset_crossfeed() noexcept {
        for (int c = 0; c < 2; ++c) { xf_lp[c].reset(); xf_line[c].reset(); xf_shadow[c].reset(); }
        xf_late_lp.reset();
    }
    void reset_topology(uint32_t t) noexcept {
        if (t == 0u) reset_binaural();
        else if (t == 1u) reset_speakers();
        else if (t == 2u) reset_transaural();
        else reset_crossfeed();
    }
    // Reset after a numerical fault (the limiter keeps its state).
    void reset_dsp_state() noexcept {
        user_eq = {};
        peq = {};
        output_stage.reset();
        fx.reset();
        for (auto& strip : strips) {
            strip.eq = {};
            strip.peq = {};
            strip.output.reset();
            strip.fx.reset();
        }
        reset_spatial_state();
    }
    void reset_spatial_state() noexcept {
        eq_ls.reset();
        eq_dlg.reset();
        eq_pres_m.reset();
        eq_pres_s.reset();
        eq_side_hp.reset();
        eq_side_hp2.reset();
        eq_mid_ap.reset();
        room.reset();
        vbass.reset();
        for (int c = 0; c < 2; ++c) { kw_in[c].reset(); kw_out[c].reset(); }
        night.reset();
        reset_binaural();
        reset_speakers();
        reset_transaural();
        reset_crossfeed();
        st_anchor = st_lap = st_mono = st_align = st_cabin = false;
        ef = 0.0;
        es = 0.0;
    }

    // Projection onto the ear axis; elevation reduces the path difference. The virtual speakers sit at spk_az (the
    // original +/-30 degrees, or the room of the user) and the farther one is heard later.
    void update_binaural_geometry(double yaw, double elevation) noexcept {
        const double az[2] = {spk_az[0] - yaw, spk_az[1] - yaw};
        for (int s = 0; s < 2; ++s) {
            const double phi = wrap_pi(az[s]);
            const double lateral = std::asin(clampd(std::sin(phi) * std::cos(elevation), -1.0, 1.0));
            const double th_l = kPi / 2.0 - lateral, th_r = kPi / 2.0 + lateral;
            bin_hs[s][0].copy_coefs(head_shadow(fs, bd_alpha(th_l)));
            bin_hs[s][1].copy_coefs(head_shadow(fs, bd_alpha(th_r)));
            const int near_ear = phi >= 0.0 ? 0 : 1;
            bin_delay_tgt[s][near_ear] = spk_dly[s];
            bin_delay_tgt[s][1 - near_ear] = itd_samples(fs, std::abs(lateral)) + spk_dly[s];
        }
        yaw_applied = yaw;
        bin_geo_dirty = false;
        if (std::abs(elevation - elevation_applied) > 1e-4) {
            // Generic pinna spectral cue, not a measured HRTF. Neutral in the horizontal plane.
            const double height = std::sin(elevation);
            use_pinna = std::abs(height) > 0.001;
            for (auto& ear : pinna) {
                if (use_pinna) ear.peak(fs, 7600.0 + 2400.0 * height, 1.6, -6.0 * std::abs(height));
                else ear.reset();
            }
            elevation_applied = elevation;
        }
    }

    // Spatial equalizer of the side channel: minimum-phase approximation (bell, Q 0.3) of the ratio
    // |(1 - Rv)(1 + Rp)| / |(1 + Rv)(1 - 0.85 Rp)| between virtual speakers at +/-deg and those
    // of a laptop at +/-13 deg (Brown-Duda model, fitted between 150 Hz and 2.2 kHz to within 0.7-1.7 dB).
    // Real speakers at another span (room of the user) scale the gain of the bell.
    void update_xtc(double deg) noexcept {
        const double d = clampd(deg, 10.0, 35.0);
        xtc_gain_db = clampd(5.0 + 0.5 * (d - 18.0), 2.0, 11.0);
        if (span_half != kLaptopHalfSpan) xtc_gain_db = xtc_span_gain_db(d, xtc_gain_db, span_half);
        xtc_eq.peak(fs, clampd(1500.0 - 60.0 * (d - 18.0), 800.0, 2000.0), 0.3, xtc_gain_db);
        xtc_applied_deg = deg;
        xtc_span_applied = span_half;
    }

    void update_eq() noexcept {
        if (std::abs(cur.ls_hz - eq_ls_hz) > 0.5 || std::abs(cur.ls_db - eq_ls_db) > 0.01) {
            eq_ls.low_shelf(fs, cur.ls_hz, cur.ls_db);
            eq_ls_hz = cur.ls_hz;
            eq_ls_db = cur.ls_db;
        }
        if (std::abs(cur.dlg_db - eq_dlg_db) > 0.01) {
            eq_dlg.peak(fs, 2500.0, 0.8, cur.dlg_db);
            eq_dlg_db = cur.dlg_db;
        }
        if (std::abs(cur.pres_db - eq_pres_db) > 0.01) {
            eq_pres_m.peak(fs, 3500.0, 1.0, cur.pres_db);
            eq_pres_s.peak(fs, 3500.0, 1.0, cur.pres_db);
            eq_pres_db = cur.pres_db;
        }
        if (std::abs(cur.f_lock - eq_flock) > 0.5) {
            eq_side_hp.highpass(fs, cur.f_lock, 0.7071);
            eq_side_hp2.highpass(fs, cur.f_lock, 0.7071);
            eq_mid_ap.allpass(fs, cur.f_lock, 0.7071);
            eq_flock = cur.f_lock;
        }
    }

    // Stages that only the output modes 3 to 7 use: they are skipped (and restart clean) while their amount is 0.
    void update_mode_stages(uint32_t frames, bool first) noexcept {
        const bool anchor_on = cur.sbd > 0.0;
        if (anchor_on && !st_anchor) {
            eq_anchor_s.reset();
            anchor_applied = -1.0;
        }
        st_anchor = anchor_on;
        if (anchor_on && std::abs(cur.sbd - anchor_applied) > 0.004) {
            eq_anchor_s.peak(fs, 2200.0, 0.9, -2.5 * cur.sbd);
            anchor_applied = cur.sbd;
        }

        const bool lap_on = cur.lap > 0.0;
        if (lap_on && !st_lap) {
            lap_hp.reset();
            r_lap.snap(0.0);
        }
        st_lap = lap_on;
        if (lap_on) {
            if (first) r_lap.snap(cur.lap);
            else r_lap.retarget(cur.lap, frames);
        }

        const bool mono_on = cur.mono > 0.0;
        if (mono_on && !st_mono) r_side.snap(1.0);
        st_mono = mono_on;
        if (mono_on) {
            const double side_t = 1.0 - cur.mono;
            if (first || (side_t == 0.0 && std::abs(r_side.v) < 1e-9)) r_side.snap(side_t);
            else r_side.retarget(side_t, frames);
        }

        const bool cabin_on = cur.car > 0.0;
        if (cabin_on && !st_cabin) {
            for (auto& ch : cabin) for (Biquad& b : ch) b.reset();
            cabin_applied = -1.0;
        }
        st_cabin = cabin_on;
        if (cabin_on && std::abs(cur.car - cabin_applied) > 0.004) {
            for (auto& ch : cabin) {
                ch[0].peak(fs, 80.0, 1.0, -3.0 * cur.car);
                ch[1].peak(fs, 220.0, 1.2, -1.5 * cur.car);
                ch[2].peak(fs, 3200.0, 0.9, 1.5 * cur.car);
            }
            cabin_applied = cur.car;
        }

        double delay_t[2] = {0.0, 0.0};
        double gain_t[2] = {1.0, 1.0};
        if (tgt.car > 0.0) delay_t[0] = std::floor(kCarDelayMs * 0.001 * fs + 0.5);
        gain_t[0] = db_to_lin(kCarTrimDb * cur.car);
        if (align_room) {
            // Loudspeakers at different distances from the listener: the nearer one waits and plays quieter.
            for (int c = 0; c < 2; ++c) {
                delay_t[c] += plan.align_dly[c];
                gain_t[c] *= plan.align_gain[c];
            }
        }
        const bool align_on = delay_t[0] != 0.0 || delay_t[1] != 0.0 || align_d[0] != 0.0 || align_d[1] != 0.0 ||
                              std::abs(gain_t[0] - 1.0) > 1e-9 || std::abs(gain_t[1] - 1.0) > 1e-9 ||
                              std::abs(r_alg[0].v - 1.0) > 1e-9 || std::abs(r_alg[1].v - 1.0) > 1e-9;
        if (align_on && !st_align) {
            for (int c = 0; c < 2; ++c) {
                align_line[c].reset();
                align_d[c] = 0.0;
                r_alg[c].snap(1.0);
            }
        }
        st_align = align_on;
        for (int c = 0; c < 2; ++c) {
            align_dt[c] = delay_t[c];
            if (!align_on) {
                align_d[c] = 0.0;
                r_alg[c].snap(1.0);
            } else if (first) {
                align_d[c] = delay_t[c];
                r_alg[c].snap(gain_t[c]);
            } else {
                r_alg[c].retarget(gain_t[c], frames);
            }
        }
    }

    void begin_block(uint32_t frames) noexcept {
        const double nf = static_cast<double>(frames);
        spatial_target = !multi && spatial_enabled.load(std::memory_order_relaxed) != 0u;
        if (block_counter == 1u) w_spatial = spatial_target ? 1.0 : 0.0;
        const bool was_running = spatial_running;
        spatial_running = spatial_target || w_spatial > 0.0;
        if (spatial_running && !was_running) {
            // Resuming after a bypass: the spatial chain restarts from a clean state, then fades in.
            reset_spatial_state();
            primed = false;
        }
        spatial_fading = spatial_running && (!spatial_target || w_spatial < 1.0);
        agc_block = spatial_running && !spatial_fading;
        const uint32_t m = sanitize_mode(active_output_mode.load(std::memory_order_relaxed));
        const uint32_t p = sanitize_profile(active_profile.load(std::memory_order_relaxed));
        const uint32_t tp = kTopology[m];
        tgt = kPresets[kBaseMode[m]][p];
        tgt.xtc_deg = kPresets[2][p].xtc_deg;
        const double rt60c = clampd(finite_or(real_room_rt60.load(std::memory_order_relaxed), 0.35f), 0.2, 0.8);
        const int amb = (sound.ambience > 0 && sound.ambience < MAXIMUS_AMBIENCE_COUNT) ? sound.ambience : 0;
        const bool user_room = amb == MAXIMUS_AMBIENCE_MY_ROOM;
        load_room();
        load_room_layout();
        // A room published while another ambience plays waits until My room is chosen.
        if (user_room && room_dirty) rebuild_room(!primed);
        uint32_t bank_id = 0;
        if (amb != MAXIMUS_AMBIENCE_PROFILE) {
            // The speakers already add their own real room.
            const double er_off = headphone_topology(tp) ? 0.0 : 8.0;
            const double rev_off = headphone_topology(tp) ? 0.0 : 10.0;
            if (user_room) {
                tgt.er_db = plan.er_db - er_off;
                tgt.rev_db = plan.rev_db - rev_off;
                tgt.rt_scale = plan.rt60 / rt60c;
                tgt.damp_hz = plan.damp_hz;
                bank_id = user_bank;
            } else if (amb <= MAXIMUS_AMBIENCE_CONCERT_HALL) {
                // Dead studio, living room, large hall.
                constexpr double early[] = {-15.0, -8.0, -4.0};
                constexpr double late[] = {-27.0, -13.0, -3.0};
                constexpr double decay[] = {0.55, 1.0, 1.65};
                const int a = amb - 1;
                tgt.er_db = early[a] - er_off;
                tgt.rev_db = late[a] - rev_off;
                tgt.rt_scale = decay[a];
            } else {
                const Venue& v = kVenues[amb - MAXIMUS_AMBIENCE_CATHEDRAL];
                tgt.er_db = v.er_db - er_off;
                tgt.rev_db = v.rev_db - rev_off;
                tgt.rt_scale = v.rt60_s / rt60c;
                tgt.damp_hz = v.damp_hz;
                bank_id = 1u + static_cast<uint32_t>(amb - MAXIMUS_AMBIENCE_CATHEDRAL);
            }
        }
        shape_for_mode(m, tgt);
        tgt.width *= sound.width_percent * 0.01;
        tone.configure(sound.output_gain_db, sound.output_pitch);
        tone.tune(sound.fx.output_preamp);
        fx.configure(sound.fx, false);
        for (auto& strip : strips) {
            strip.tone.configure(sound.output_gain_db, sound.output_pitch);
            strip.tone.tune(sound.fx.output_preamp);
            strip.fx.configure(sound.fx, false);
        }

        const bool first = !primed;
        if (first) {
            cur = tgt;
            for (uint32_t t = 0; t < kTopologyCount; ++t) {
                w_mode[t] = (t == tp) ? 1.0 : 0.0;
                topo_on[t] = false;
            }
            room_scale = room_scale_tgt;
        } else {
            smooth(cur, tgt, block_coef(nf, 0.08, fs));
            room_scale += block_coef(nf, 1.0, fs) * (room_scale_tgt - room_scale);
        }
        mode = m;
        topo = tp;
        align_room = user_room && !headphone_topology(tp) && m != static_cast<uint32_t>(MAXIMUS_OUTPUT_CAR);
        follow_room_geometry(user_room, first, frames);

        const bool vb_before = topo_on[1] || topo_on[2];
        fading = false;
        for (uint32_t t = 0; t < kTopologyCount; ++t) {
            const bool on = (t == tp) || w_mode[t] > 0.0;
            if (on && !topo_on[t]) reset_topology(t);
            topo_on[t] = on;
            if (t != tp && w_mode[t] > 0.0) fading = true;
        }
        if (!vb_before && (topo_on[1] || topo_on[2])) vbass.reset();

        update_eq();
        update_mode_stages(frames, first);
        user_eq.update(sound.eq, fs);
        for (auto& strip : strips) strip.eq.follow(user_eq);
        peq.update(peq_cfg, fs);
        for (auto& strip : strips) strip.peq.follow(peq);
        output_stage.configure(fs, output_cfg);
        for (auto& strip : strips) strip.output.configure(fs, output_cfg);
        if (output_cfg_set) limiter.ceil_lin = maximus_output::ceiling_linear(output_cfg.ceiling_tenths);
        const bool span_stale = std::abs(span_half - xtc_span_applied) > 0.05 ||
                                (span_half == kLaptopHalfSpan && xtc_span_applied != kLaptopHalfSpan);
        if (std::abs(cur.xtc_deg - xtc_applied_deg) > 0.01 || span_stale) update_xtc(cur.xtc_deg);
        const double t60 = rt60c * cur.rt_scale;
        if (std::abs(t60 - room.t60) > 0.005) room.set_t60(t60);
        if (std::abs(cur.damp_hz - room.damp_hz) > 2.0) room.set_damping(cur.damp_hz);
        if (first) room.snap_bank(bank_id);
        else room.select_bank(bank_id);

        const double yaw_t = clampd(finite_or(head_yaw_rad.load(std::memory_order_relaxed), 0.0f), -kPi / 2.0, kPi / 2.0);
        const double elevation_t = clampd(-finite_or(head_pitch_rad.load(std::memory_order_relaxed), 0.0f), -kPi / 2, kPi / 2);
        const double glide = first ? 1.0 : block_coef(nf, 0.05, fs);
        yaw_s += glide * (yaw_t - yaw_s);
        elevation_s += glide * (elevation_t - elevation_s);
        const double elevation_b = clampd(elevation_s + spk_el, -kPi / 2.0, kPi / 2.0);
        if (topo_on[0] && (bin_geo_dirty || std::abs(yaw_s - yaw_applied) > 1e-4 || std::abs(elevation_b - elevation_applied) > 1e-4))
            update_binaural_geometry(yaw_s, elevation_b);
        for (int s = 0; s < 2; ++s) {
            for (int e = 0; e < 2; ++e) {
                if (first) bin_delay[s][e] = bin_delay_tgt[s][e];
                bin_delay_step[s][e] = (bin_delay_tgt[s][e] - bin_delay[s][e]) / nf;
            }
        }

        const double width_t = std::min(cur.width, width_cap);
        const double ambience = sound.ambience_percent * 0.01;
        const double er_t = db_to_lin(cur.er_db) * room_scale * ambience;
        const double rev_t = db_to_lin(cur.rev_db) * room_scale * ambience;
        if (first) {
            r_width.snap(width_t);
            r_er.snap(er_t);
            r_rev.snap(rev_t);
            r_vbass.snap(cur.vbass);
            r_night.snap(cur.night);
            r_agc.snap(agc_gain);
        } else {
            r_width.retarget(width_t, frames);
            r_er.retarget(er_t, frames);
            r_rev.retarget(rev_t, frames);
            r_vbass.retarget(cur.vbass, frames);
            r_night.retarget(cur.night, frames);
            r_agc.retarget(agc_gain, frames);
        }
        const bool late_needed = r_rev.v > 1e-5 || rev_t > 1e-5;
        if (late_needed && !room.late_running) room.reset_late();
        room.late_running = late_needed;
        primed = true;
    }

    // Headphones: head equalization (inverse of the near shadow + regularized compensation of the
    // crossed path), then rendering of the two virtual speakers to each ear.
    inline void binaural(double l, double r, double& out_l, double& out_r) noexcept {
        const double x[2] = {l, r};
        for (int c = 0; c < 2; ++c) {
            const double u = bin_inv[c].process(x[c]);
            const double rec = bin_q[c].process(bin_line[c].tapf(bin_d_nom[c] - 1.0));
            bin_line[c].push(u - kShufflerReg * rec);
        }
        double ear[2] = {0.0, 0.0};
        for (int s = 0; s < 2; ++s) {
            const double g = bin_gain_on ? r_bg[s].next() : 1.0;
            for (int e = 0; e < 2; ++e) {
                bin_delay[s][e] += bin_delay_step[s][e];
                const double v = bin_hs[s][e].process(bin_line[s].tapf(bin_delay[s][e]));
                ear[e] += bin_gain_on ? g * v : v;
            }
        }
        out_l = use_pinna ? pinna[0].process(ear[0]) : ear[0];
        out_r = use_pinna ? pinna[1].process(ear[1]) : ear[1];
    }

    inline double xtc_side(double s) noexcept { return xtc_eq.process(s); }

    // Delayed output channel (car cabin alignment): the delay slews, so a change never clicks.
    inline double align_tap(int c) noexcept {
        double d = align_d[c];
        const double dt = align_dt[c];
        if (d != dt) {
            d = std::abs(dt - d) <= kAlignSlew ? dt : d + (dt > d ? kAlignSlew : -kAlignSlew);
            align_d[c] = d;
        }
        const uint32_t i = static_cast<uint32_t>(d);
        return static_cast<double>(i) == d ? align_line[c].tap(i) : align_line[c].tapf(d);
    }

    int32_t process_rt(const float* in, float* out, uint32_t frames) noexcept {
        if (!in || !out || frames == 0u) return -1;
        const int64_t t_start = now_ticks();
#if MAXIMUS_X86
        const unsigned int old_csr = _mm_getcsr();
        _mm_setcsr(old_csr | 0x8040u);  // FTZ + DAZ: no denormals in the filter tails
#endif
        ++block_counter;
        begin_block(frames);

        const bool run_c = topo_on[0], run_e = topo_on[1], run_t = topo_on[2], run_x = topo_on[3];
        const bool run_vb = run_e || run_t;
        const bool run_late = room.late_running;
        const bool run_spatial = spatial_running, spatial_fade = spatial_fading, spatial_up = spatial_target;
        const double safe_target = safe_hold_blocks > 0u ? 1.0 : 0.0;
        const uint32_t tm = topo;
        const bool do_anchor = st_anchor, do_lap = st_lap, do_mono = st_mono, do_align = st_align, do_cabin = st_cabin;

        bool anomaly = false, fault = false;
        double acc_ll = 0.0, acc_rr = 0.0, acc_lr = 0.0, acc_m2 = 0.0, acc_s2 = 0.0;
        double acc_kin = 0.0, acc_kout = 0.0, acc_tr = 0.0;

        for (uint32_t n = 0; n < frames; ++n) {
            double xl = in[2u * n];
            double xr = in[2u * n + 1u];
            const bool bad = !finite2(xl, xr);
            if (bad) { anomaly = true; xl = 0.0; xr = 0.0; }

            acc_ll += xl * xl;
            acc_rr += xr * xr;
            acc_lr += xl * xr;
            const double kl = kw_in[0].process(xl);
            const double kr = kw_in[1].process(xr);
            acc_kin += kl * kl + kr * kr;
            const double am = 0.5 * std::abs(xl + xr);
            ef += (am > ef ? ef_att : ef_rel) * (am - ef);
            es += es_a * (ef - es);
            acc_tr += clampd((ef - es) / (es + 1e-5), 0.0, 1.0);
            const double m_in = 0.5 * (xl + xr);
            const double s_in = 0.5 * (xl - xr);
            acc_m2 += m_in * m_in;
            acc_s2 += s_in * s_in;

            double yl = xl, yr = xr;
            if (!fault) {
                if (run_spatial) {
                    if (fading) {
                        double others = 0.0;
                        for (uint32_t t = 0; t < kTopologyCount; ++t) {
                            if (t == tm) continue;
                            w_mode[t] = std::max(0.0, w_mode[t] - fade_step);
                            others += w_mode[t];
                        }
                        w_mode[tm] = 1.0 - others;
                    }
                    const double wc = w_mode[0], we = w_mode[1], wt = w_mode[2], wx = w_mode[3];
                    const double w = r_width.next();
                    const double er_g = r_er.next();
                    const double rev_g = r_rev.next();
                    const double vb_g = r_vbass.next();
                    const double nt = r_night.next();
                    const double agc = r_agc.next();

                    const double s_pre = eq_pres_s.process(s_in);
                    const double m = eq_mid_ap.process(eq_pres_m.process(eq_dlg.process(eq_ls.process(m_in))));
                    const double s_hp = eq_side_hp2.process(eq_side_hp.process(do_anchor ? eq_anchor_s.process(s_pre) : s_pre));

                    room.push(m + s_hp, m - s_hp);
                    const double near_l = room.near_sum(0);
                    const double near_r = room.near_sum(1);
                    double late_l = 0.0, late_r = 0.0;
                    if (run_late) room.late(late_l, late_r);
                    double m_vb = run_vb ? m + vb_g * vbass.process(m) : m;
                    if (do_lap) m_vb += r_lap.next() * (lap_hp.process(m_vb) - m_vb);

                    double mo = 0.0, so = 0.0;
                    if (run_c) {
                        double el = 0.0, er = 0.0;
                        binaural(m + w * s_hp, m - w * s_hp, el, er);
                        el += er_g * (near_l + room.shadow[0].process(room.far_sum(0)));
                        er += er_g * (near_r + room.shadow[1].process(room.far_sum(1)));
                        const double lm = 0.5 * (late_l + late_r);
                        const double ls = 0.5 * (late_l - late_r);
                        const double ls_hp = ls - late_side_lp.process(ls);
                        el += rev_g * (lm + ls_hp);
                        er += rev_g * (lm - ls_hp);
                        mo += wc * 0.5 * (el + er);
                        so += wc * 0.5 * (el - er);
                    }
                    if (run_x) {
                        const double l = m + w * s_hp, r = m - w * s_hp;
                        const double pl = xf_lp[0].process(l), pr = xf_lp[1].process(r);
                        xf_line[0].push(pl);
                        xf_line[1].push(pr);
                        const double dl = xf_line[0].tapf(xf_delay), dr = xf_line[1].tapf(xf_delay);
                        double el = l - kCrossfeedGain * (pl - dr);
                        double er = r - kCrossfeedGain * (pr - dl);
                        el += er_g * (near_l + xf_shadow[0].process(room.far_sum(0)));
                        er += er_g * (near_r + xf_shadow[1].process(room.far_sum(1)));
                        const double lm = 0.5 * (late_l + late_r);
                        const double ls = 0.5 * (late_l - late_r);
                        const double ls_hp = ls - xf_late_lp.process(ls);
                        el += rev_g * (lm + ls_hp);
                        er += rev_g * (lm - ls_hp);
                        mo += wx * 0.5 * (el + er);
                        so += wx * 0.5 * (el - er);
                    }
                    const double rl = er_g * near_l + rev_g * late_l;
                    const double rr = er_g * near_r + rev_g * late_r;
                    if (run_e) {
                        const double lo = spk_side_lp.process(s_hp);
                        mo += we * (m_vb + 0.5 * (rl + rr));
                        so += we * (lo + w * (s_hp - lo) + 0.5 * (rl - rr));
                    }
                    if (run_t) {
                        mo += wt * (m_vb + 0.5 * (rl + rr));
                        so += wt * xtc_side(w * s_hp + 0.5 * (rl - rr));
                    }
                    if (do_mono) so *= r_side.next();
                    const double km = kw_out[0].process(mo);
                    const double ks = kw_out[1].process(so);
                    double k_out = km * km + (wc + we + 0.5 * wt + wx) * ks * ks;

                    yl = agc * (mo + so);
                    yr = agc * (mo - so);
                    if (do_align) {
                        const double g0 = r_alg[0].next(), g1 = r_alg[1].next();
                        align_line[0].push(yl);
                        align_line[1].push(yr);
                        yl = g0 * align_tap(0);
                        yr = g1 * align_tap(1);
                        k_out *= 0.5 * (g0 * g0 + g1 * g1);
                    }
                    if (do_cabin) {
                        yl = cabin[0][2].process(cabin[0][1].process(cabin[0][0].process(yl)));
                        yr = cabin[1][2].process(cabin[1][1].process(cabin[1][0].process(yr)));
                    }
                    acc_kout += k_out;
                    const double kn = 1.0 + nt * (night.process(yl, yr) - 1.0);
                    yl *= kn;
                    yr *= kn;
                    if (spatial_fade) {
                        w_spatial = clampd(w_spatial + (spatial_up ? fade_step : -fade_step), 0.0, 1.0);
                        yl = xl + w_spatial * (yl - xl);
                        yr = xr + w_spatial * (yr - xr);
                    }
                }
                tone.process(yl, yr);
                fx.process(yl, yr);
                user_eq.process(yl, yr);
                peq.process(yl, yr);
                output_stage.process(yl, yr);

                safe_blend += 0.002 * (safe_target - safe_blend);
                yl += safe_blend * (xl - yl);
                yr += safe_blend * (xr - yr);

                if (!finite2(yl, yr) || std::abs(yl) > 8.0 || std::abs(yr) > 8.0) {
                    fault = true;
                    anomaly = true;
                    yl = xl;
                    yr = xr;
                }
            }
            limiter.process(yl, yr);
            if (bad) { yl = 0.0; yr = 0.0; }
            out[2u * n] = static_cast<float>(yl);
            out[2u * n + 1u] = static_cast<float>(yr);
        }
#if MAXIMUS_X86
        _mm_setcsr(old_csr);
#endif
        end_block(frames, t_start, anomaly, fault, acc_ll, acc_rr, acc_lr, acc_m2, acc_s2, acc_kin, acc_kout, acc_tr);
        return 0;
    }

    // Any non-stereo format: each pair goes through its strip (preamp, pitch, effects, EQ), then the shared
    // limiter. The whole frame is read before it is written: in == out is allowed.
    int32_t process_multi(const float* in, float* out, uint32_t frames) noexcept {
        if (!in || !out || frames == 0u) return -1;
        const int64_t t_start = now_ticks();
#if MAXIMUS_X86
        const unsigned int old_csr = _mm_getcsr();
        _mm_setcsr(old_csr | 0x8040u);
#endif
        ++block_counter;
        begin_block(frames);

        const uint32_t count = channels;
        const maximus_dsp::ChannelPair lead = pairs[0];
        const double safe_target = safe_hold_blocks > 0u ? 1.0 : 0.0;
        bool anomaly = false, fault = false;
        double acc_ll = 0.0, acc_rr = 0.0, acc_lr = 0.0, acc_m2 = 0.0, acc_s2 = 0.0;
        double x[MAXIMUS_MAX_CHANNELS], y[MAXIMUS_MAX_CHANNELS];

        for (uint32_t n = 0; n < frames; ++n) {
            const float* src = in + static_cast<size_t>(n) * count;
            bool bad = false;
            for (uint32_t c = 0; c < count; ++c) {
                x[c] = src[c];
                bad = bad || !std::isfinite(x[c]);
            }
            if (bad) {
                anomaly = true;
                for (uint32_t c = 0; c < count; ++c) x[c] = 0.0;
            }
            const double xl = x[lead.left], xr = x[lead.right];
            acc_ll += xl * xl;
            acc_rr += xr * xr;
            acc_lr += xl * xr;
            acc_m2 += 0.25 * (xl + xr) * (xl + xr);
            acc_s2 += 0.25 * (xl - xr) * (xl - xr);

            for (uint32_t c = 0; c < count; ++c) y[c] = x[c];
            if (!fault) {
                for (uint32_t i = 0; i < pair_count; ++i) {
                    const maximus_dsp::ChannelPair p = pairs[i];
                    double l = x[p.left], r = x[p.right];
                    pair_tone[i]->process(l, r);
                    pair_fx[i]->process(l, r);
                    pair_eq[i]->process(l, r);
                    pair_peq[i]->process(l, r);
                    if (p.symmetric) pair_output[i]->process(l, r);
                    y[p.left] = l;
                    if (p.right != p.left) y[p.right] = r;
                }
                safe_blend += 0.002 * (safe_target - safe_blend);
                bool sane = true;
                for (uint32_t c = 0; c < count; ++c) {
                    y[c] += safe_blend * (x[c] - y[c]);
                    sane = sane && std::isfinite(y[c]) && std::abs(y[c]) <= 8.0;
                }
                if (!sane) {
                    fault = true;
                    anomaly = true;
                    for (uint32_t c = 0; c < count; ++c) y[c] = x[c];
                }
            }
            limiter.process(y, count);
            float* dst = out + static_cast<size_t>(n) * count;
            for (uint32_t c = 0; c < count; ++c) dst[c] = bad ? 0.0f : static_cast<float>(y[c]);
        }
#if MAXIMUS_X86
        _mm_setcsr(old_csr);
#endif
        end_block(frames, t_start, anomaly, fault, acc_ll, acc_rr, acc_lr, acc_m2, acc_s2, 0.0, 0.0, 0.0);
        return 0;
    }

    void end_block(uint32_t frames, int64_t t_start, bool anomaly, bool fault,
                   double acc_ll, double acc_rr, double acc_lr, double acc_m2, double acc_s2,
                   double acc_kin, double acc_kout, double acc_tr) noexcept {
        const double nf = static_cast<double>(frames);

        // Slow analysis (tau 0.4 s): interaural correlation and side/mid ratio of the input.
        const double in_ms = (acc_ll + acc_rr) / (2.0 * nf);
        if (in_ms > 1e-7) {
            const double k = stats_primed ? block_coef(nf, 0.4, fs) : 1.0;
            st_ll += k * (acc_ll / nf - st_ll);
            st_rr += k * (acc_rr / nf - st_rr);
            st_lr += k * (acc_lr / nf - st_lr);
            st_m2 += k * (acc_m2 / nf - st_m2);
            st_s2 += k * (acc_s2 / nf - st_s2);
            stats_primed = true;
            const double ic = clampd(std::abs(st_lr) / std::sqrt(st_ll * st_rr + 1e-30), 0.0, 1.0);
            width_cap = clampd(std::sqrt(1.0 / std::max(st_s2 / (st_m2 + 1e-12), 1e-3)), 0.5, 4.0);
            room_scale_tgt = (0.6 + 0.4 * ic) * (1.0 - 0.25 * acc_tr / nf);
        }

        // Loudness matching (ITU-R BS.1770, 2.5 s time constant, -6..+3 dB): each mode and profile
        // is compared with the input at equal loudness, without the "louder = better" effect.
        const double e_in = acc_kin / nf;
        if (!fault && agc_block && e_in > 1e-5) {
            const double e_out = 2.0 * acc_kout / nf;
            if (!agc_primed) {
                agc_in = e_in;
                agc_out = e_out;
                agc_primed = true;
            } else {
                const double k = block_coef(nf, 2.5, fs);
                agc_in += k * (e_in - agc_in);
                agc_out += k * (e_out - agc_out);
            }
            if (agc_out > 1e-12) {
                const double target = clampd(std::sqrt(agc_in / agc_out), 0.5011872336272722, 1.4125375446227544);
                agc_gain += block_coef(nf, 0.2, fs) * (target - agc_gain);
            }
        }

        const double dt = nf / fs;
        const double rms_db = 10.0 * std::log10(std::max(in_ms, 1e-12));
        if (rms_db > -18.0) dose += 1e-4 * std::pow(2.0, (rms_db + 18.0) / 3.0) * dt / 0.01;
        else dose -= 2e-5 * dt / 0.01;
        dose = clampd(dose, 0.0, 2.0);

        const double cb_us = static_cast<double>(now_ticks() - t_start) * qpc_to_us;
        if (cb_us > 0.85 * dt * 1e6) anomaly = true;
        if (anomaly) {
            safe_hold_blocks = 120u;
            tel_watchdogs.fetch_add(1u, std::memory_order_relaxed);
        } else if (safe_hold_blocks > 0u) {
            --safe_hold_blocks;
        }
        if (fault) reset_dsp_state();

        const double wv = r_width.v;
        tel_blocks.store(block_counter, std::memory_order_relaxed);
        tel_width.store(static_cast<float>((w_mode[0] + w_mode[1] + w_mode[3]) * wv + w_mode[2] * wv * db_to_lin(xtc_gain_db)),
                        std::memory_order_relaxed);
        tel_ext.store(static_cast<float>(room_scale * clampd(db_to_lin(cur.er_db) / 0.7, 0.0, 1.0)), std::memory_order_relaxed);
        tel_dlg.store(static_cast<float>(std::pow(10.0, cur.dlg_db / 20.0)), std::memory_order_relaxed);
        tel_flock.store(static_cast<float>(cur.f_lock), std::memory_order_relaxed);
        tel_safe_blend.store(static_cast<float>(safe_blend), std::memory_order_relaxed);
        tel_dose.store(static_cast<float>(dose), std::memory_order_relaxed);
        tel_cb_us.store(static_cast<float>(cb_us), std::memory_order_relaxed);
    }
};

namespace {
inline float clamp_finite(float x, float fallback, float lo, float hi) noexcept {
    return std::clamp(finite_or(x, fallback), lo, hi);
}
}

extern "C" {

MAXIMUS_API MaximusEngine* maximus_create(const MaximusConfig* cfg) {
    if (!cfg || cfg->channels > MAXIMUS_MAX_CHANNELS) return nullptr;
    MaximusEngine* eng = new (std::nothrow) MaximusEngine();
    if (!eng) return nullptr;

    eng->cfg = *cfg;
    eng->active_output_mode.store(static_cast<uint32_t>(cfg->output_mode), std::memory_order_relaxed);
    eng->active_profile.store(static_cast<uint32_t>(cfg->profile), std::memory_order_relaxed);
    eng->head_yaw_rad.store(finite_or(cfg->head_yaw_rad, 0.0f), std::memory_order_relaxed);
    eng->head_pitch_rad.store(finite_or(cfg->head_pitch_rad, 0.0f), std::memory_order_relaxed);
    eng->real_room_rt60.store(clamp_finite(cfg->real_room_rt60_s, 0.35f, 0.10f, 1.50f), std::memory_order_relaxed);
    eng->room_uncertainty.store(clamp_finite(cfg->sensor_uncertainty, 0.12f, 0.02f, 0.80f), std::memory_order_relaxed);
#if defined(_WIN32)
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    eng->qpc_to_us = freq.QuadPart > 0 ? 1e6 / static_cast<double>(freq.QuadPart) : 0.0;
#else
    eng->qpc_to_us = 1e-3;
#endif
    try {
        eng->init_dsp();
    } catch (...) {
        delete eng;
        return nullptr;
    }
    return eng;
}

MAXIMUS_API void maximus_destroy(MaximusEngine* engine) {
    delete engine;
}

MAXIMUS_API void maximus_set_head_pose(MaximusEngine* engine, float yaw_rad, float pitch_rad, float pose_uncertainty) {
    if (!engine) return;
    engine->head_yaw_rad.store(finite_or(yaw_rad, 0.0f), std::memory_order_relaxed);
    engine->head_pitch_rad.store(finite_or(pitch_rad, 0.0f), std::memory_order_relaxed);
    engine->pose_uncertainty.store(clamp_finite(pose_uncertainty, 0.1f, 0.01f, 0.80f), std::memory_order_relaxed);
}

MAXIMUS_API void maximus_set_mode(MaximusEngine* engine, MaximusOutputMode output_mode, MaximusContentProfile profile) {
    if (!engine) return;
    engine->active_output_mode.store(static_cast<uint32_t>(output_mode), std::memory_order_relaxed);
    engine->active_profile.store(static_cast<uint32_t>(profile), std::memory_order_relaxed);
}

MAXIMUS_API int32_t maximus_set_preamp_model(MaximusEngine* engine, MaximusPreampModel model) {
    if (!engine || static_cast<unsigned>(model) >= MAXIMUS_PREAMP_COUNT) return -1;
    engine->tone.setModel(model);
    for (auto& strip : engine->strips) strip.tone.setModel(model);
    return 0;
}

MAXIMUS_API int32_t maximus_set_sound_settings(MaximusEngine* engine, const MaximusSoundSettings* sound) {
    if (!engine || !sound || !maximus_eq::valid(*sound)) return -1;
    engine->sound = *sound;
    if (maximus_eq::is_flat(sound->eq)) engine->sound.eq = maximus_eq::flat;
    return 0;
}

MAXIMUS_API int32_t maximus_set_parametric_eq(MaximusEngine* engine, const MaximusParametricEq* peq) {
    if (!engine || !peq || !maximus_peq::valid(*peq)) return -1;
    engine->peq_cfg = maximus_peq::is_off(*peq) ? maximus_peq::off : *peq;
    return 0;
}

MAXIMUS_API int32_t maximus_set_output_options(MaximusEngine* engine, const MaximusOutputOptions* options) {
    if (!engine || !options || !maximus_output::valid(*options)) return -1;
    engine->output_cfg = *options;
    engine->output_cfg_set = true;
    return 0;
}

MAXIMUS_API void maximus_set_spatial(MaximusEngine* engine, int32_t enabled) {
    if (engine) engine->spatial_enabled.store(enabled ? 1u : 0u, std::memory_order_relaxed);
}

MAXIMUS_API void maximus_set_real_room_rt60(MaximusEngine* engine, float rt60_seconds, float uncertainty) {
    if (!engine) return;
    engine->real_room_rt60.store(clamp_finite(rt60_seconds, 0.35f, 0.10f, 1.50f), std::memory_order_relaxed);
    engine->room_uncertainty.store(clamp_finite(uncertainty, 0.12f, 0.02f, 0.80f), std::memory_order_relaxed);
}

MAXIMUS_API int32_t maximus_set_room(MaximusEngine* engine, const MaximusRoom* room) {
    if (!engine || !room || !maximus_room::Valid(*room)) return -1;
    engine->publish_room(*room);
    return 0;
}

MAXIMUS_API int32_t maximus_set_room_layout(MaximusEngine* engine, const MaximusRoomLayout* layout) {
    if (!engine || !layout || !maximus_room_layout::ValidShape(*layout)) return -1;
    engine->publish_room_layout(*layout);
    return 0;
}

MAXIMUS_API int32_t maximus_process_stereo_f32(
    MaximusEngine* engine, const float* in_interleaved, float* out_interleaved, uint32_t num_frames) {
    if (!engine || engine->multi) return -1;
    return engine->process_rt(in_interleaved, out_interleaved, num_frames);
}

MAXIMUS_API int32_t maximus_process_f32(MaximusEngine* engine, const float* in_interleaved, float* out_interleaved,
                                        uint32_t num_frames) {
    if (!engine) return -1;
    return engine->multi ? engine->process_multi(in_interleaved, out_interleaved, num_frames)
                         : engine->process_rt(in_interleaved, out_interleaved, num_frames);
}

MAXIMUS_API uint32_t maximus_get_latency_frames(const MaximusEngine* engine) {
    return engine ? engine->limiter.L + Limiter::kTruePeakLookahead : 0u;
}

MAXIMUS_API void maximus_get_telemetry(const MaximusEngine* engine, MaximusTelemetry* out) {
    if (!engine || !out) return;
    out->processed_blocks        = engine->tel_blocks.load(std::memory_order_relaxed);
    out->current_width           = engine->tel_width.load(std::memory_order_relaxed);
    out->current_externalization = engine->tel_ext.load(std::memory_order_relaxed);
    out->current_dialogue_gain   = engine->tel_dlg.load(std::memory_order_relaxed);
    out->current_f_lock_hz       = engine->tel_flock.load(std::memory_order_relaxed);
    out->safe_fallback_blend     = engine->tel_safe_blend.load(std::memory_order_relaxed);
    out->dose_p0b_ratio          = engine->tel_dose.load(std::memory_order_relaxed);
    out->last_callback_us        = engine->tel_cb_us.load(std::memory_order_relaxed);
    out->watchdog_triggers       = engine->tel_watchdogs.load(std::memory_order_relaxed);
}

}

#if defined(_WIN32)
BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID /*lpReserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}
#endif
