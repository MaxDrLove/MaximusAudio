// DSP test of the static engine (maximus_engine, public API in MaximusAudio.h), with no Windows service, registry or audio
// device: every check renders synthetic signals offline (48 kHz, blocks of 256 frames) through the C API and measures
// the result with single-frequency DFTs, cross-correlation and bit-exact hashes.
// Covers: nominal processing and the NaN/Inf watchdog, the 3D scene, the GOD profile and tube preamps, the interaural
// cues of headphones, the true peak limiter, transaural widening, dialogue, user sound settings (EQ, effects, rack),
// multichannel layouts, the parametric EQ, the output options, golden hashes of the original modes, and My room.
// Run: maximus_engine_test with no argument (CTest name maximus_engine_dsp). Each check prints a line starting with
// OK or FAIL. Exit code: 0 = all passed, 1 = the engine could not be created, 2 = nominal or NaN/Inf stress failed,
// 3 = at least one measured check failed. The output is deterministic, so a tolerance is a regression threshold.
// Isolation: nothing is shared with the machine; each render owns its engine instance.
#include "MaximusAudio.h"
#include "EqualizerSettings.h"
#include "MaximusRoom.h"
#include "OutputOptionsSettings.h"
#include "ParametricEqSettings.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;
// Sample rate of every render of this file.
constexpr uint32_t kFs = 48000;

// Renders the interleaved stereo input x once through a fresh engine (blocks of 256 frames) and returns the output, or
// an empty vector when the engine refuses a call. sound and room are optional; at frame bypassAt the sound settings are
// reset to the defaults (a change while playing); yaw and elevation are the head direction in radians. clean tells if
// the watchdog stayed silent during the render.
std::vector<float> run_engine_once(MaximusOutputMode mode, MaximusContentProfile profile, const std::vector<float>& x,
                                   const MaximusSoundSettings* sound, size_t bypassAt, float yaw, float elevation,
                                   MaximusPreampModel model, bool& clean, const MaximusRoom* room = nullptr) {
    MaximusConfig c{};
    c.sample_rate = kFs;
    c.max_block_frames = 256;
    c.output_mode = mode;
    c.head_yaw_rad = yaw;
    c.head_pitch_rad = -elevation;
    c.profile = profile;
    c.true_peak_limit_db = -1.0f;
    c.real_room_rt60_s = 0.35f;
    c.sensor_uncertainty = 0.08f;
    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> e(maximus_create(&c), maximus_destroy);
    if (!e) return {};
    if (maximus_set_preamp_model(e.get(), model) != 0) return {};
    if (sound && maximus_set_sound_settings(e.get(), sound) != 0) return {};
    if (room && maximus_set_room(e.get(), room) != 0) return {};
    std::vector<float> y(x.size(), 0.0f);
    const size_t frames = x.size() / 2;
    for (size_t f = 0; f < frames; f += 256) {
        if (f == bypassAt && maximus_set_sound_settings(e.get(), &maximus_eq::defaults) != 0) return {};
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(256, frames - f));
        if (maximus_process_stereo_f32(e.get(), x.data() + 2 * f, y.data() + 2 * f, n) != 0) return {};
    }
    MaximusTelemetry t{};
    maximus_get_telemetry(e.get(), &t);
    clean = t.watchdog_triggers == 0;
    return y;
}

// The engine watchdog compares the duration of a block with its real time: on a loaded machine it can fire and
// change the output, so a render during which it fired is repeated.
// Same as run_engine_once but retried up to 20 times; empty when the engine fails or never renders cleanly.
std::vector<float> run_engine(MaximusOutputMode mode, MaximusContentProfile profile, const std::vector<float>& x,
                              const MaximusSoundSettings* sound = nullptr, size_t bypassAt = SIZE_MAX,
                              float yaw = 0, float elevation = 0, MaximusPreampModel model = MAXIMUS_PREAMP_CLEAN,
                              const MaximusRoom* room = nullptr) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        bool clean = false;
        auto y = run_engine_once(mode, profile, x, sound, bypassAt, yaw, elevation, model, clean, room);
        if (clean || y.empty()) return y;
    }
    return {};
}

// Amplitude at frequency f (whole number of periods in the window) of a*L + b*R, by single-frequency DFT.
double tone(const std::vector<float>& y, double a, double b, size_t start, size_t n, double f) {
    double re = 0.0, im = 0.0;
    for (size_t i = start; i < start + n; ++i) {
        const double v = a * y[2 * i] + b * y[2 * i + 1];
        const double ph = 2.0 * kPi * f * static_cast<double>(i) / kFs;
        re += v * std::cos(ph);
        im -= v * std::sin(ph);
    }
    return 2.0 * std::sqrt(re * re + im * im) / static_cast<double>(n);
}

// Level in dB of an amplitude ratio (floored at -240 dB so that silence does not give minus infinity).
double db(double x) { return 20.0 * std::log10(std::max(x, 1e-12)); }

// 3D scene: for headphones, a head turned left or right must shift the level of a 3 kHz tone between the ears (more
// than 3 dB each way), and an elevated head must change the 9.7 kHz / 5.5 kHz contrast (spectral pinna cue, more than
// 4 dB between looking up and down). In speaker mode the head angles must have no effect at all (bit-identical).
bool check_scene() {
    std::vector<float> x(kFs * 2);
    auto dry = maximus_eq::defaults;
    dry.ambience_percent = 0;
    for (size_t n = 0; n < kFs; ++n) {
        const double t = 2 * kPi * static_cast<double>(n) / kFs;
        x[2*n] = x[2*n+1] = static_cast<float>(.025 * (std::sin(3000*t) + std::sin(5500*t) + std::sin(9700*t)));
    }
    auto run = [&](float yaw, float elevation, MaximusOutputMode mode = MAXIMUS_OUTPUT_BINAURAL) {
        return run_engine(mode, MAXIMUS_PROFILE_FIDELITY, x, &dry, SIZE_MAX, yaw, elevation);
    };
    const auto left = run(-.8f, 0), right = run(.8f, 0), up = run(0, 1.05f), down = run(0, -1.05f);
    if (left.empty() || right.empty() || up.empty() || down.empty()) return false;
    auto lr = [](const auto& y) { return db(tone(y, 1, 0, 24000, 19200, 3000) / tone(y, 0, 1, 24000, 19200, 3000)); };
    auto vertical = [](const auto& y) { return db(tone(y, .5, .5, 24000, 19200, 9700) /
                                                   tone(y, .5, .5, 24000, 19200, 5500)); };
    const auto flat = run(0, 0, MAXIMUS_OUTPUT_SPEAKERS);
    const double height = vertical(down) - vertical(up);
    const bool ok = lr(left) > 3 && lr(right) < -3 && height > 4 && !flat.empty() && flat == run(.8f, 1.05f, MAXIMUS_OUTPUT_SPEAKERS);
    std::printf("[%s 3D scene] L/R left=%+.2f dB, right=%+.2f dB, up/down contrast=%.2f dB\n",
                ok ? "OK" : "FAIL", lr(left), lr(right), height);
    return ok;
}

// GOD profile on speakers must keep the tonal balance (center at 500 Hz and 2 kHz within 1 dB of the input and within
// 0.8 dB of each other, side at 3 kHz boosted by 0.2 to 2 dB) and the dynamics (a signal 3 times louder stays 3 times
// louder within 0.3 dB). Then each tube model (ECC82, ECC81, ECC83 and the others) must color a 1 kHz sine with
// harmonics in a window (H2 between -66 and -14 dBc, H3 between -60 and -10 dBc), the clean model must stay below
// -80 dBc, and the preamp saturation and bias settings must move the harmonics in the right direction.
bool check_god_and_tubes() {
    std::vector<float> x(kFs * 2);
    for (size_t i = 0; i < kFs; ++i) {
        const double t = 2*kPi*i/kFs;
        const double center = .055 * std::sin(500*t) + .045 * std::sin(2000*t);
        const double side = .02 * std::sin(3000*t);
        x[2*i] = static_cast<float>(center + side); x[2*i+1] = static_cast<float>(center - side);
    }
    const auto god = run_engine(MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_PROFILE_GOD, x);
    if (god.empty()) return false;
    auto measure = [](const auto& y, double hz, bool side = false) {
        return tone(y, .5, side ? -.5 : .5, 24000, 19200, hz);
    };
    const double low = db(measure(god, 500) / .055), mid = db(measure(god, 2000) / .045);
    const double side = db(measure(god, 3000, true) / .02);
    for (auto& sample : x) sample *= 3;
    const auto louder = run_engine(MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_PROFILE_GOD, x);
    if (louder.empty()) return false;
    const double dynamics = db(measure(louder, 500) / measure(god, 500));
    bool ok = std::abs(low) < 1 && std::abs(mid) < 1 && std::abs(low-mid) < .8 && side > .2 && side < 2 &&
              std::abs(dynamics - db(3)) < .3;
    std::printf("[%s GOD speakers] center 500 Hz / 2 kHz=%+.2f/%+.2f dB; side 3 kHz=%+.2f dB; dynamics=%.2f dB\n",
                ok ? "OK" : "FAIL", low, mid, side, dynamics);
    for (size_t i = 0; i < kFs; ++i) x[2*i] = x[2*i+1] = static_cast<float>(.45 * std::sin(2*kPi*1000*i/kFs));
    auto dry = maximus_eq::defaults;
    dry.ambience_percent = 0;
    struct Harmonics { double h2, h3; };
    auto harmonics = [&](MaximusPreampModel model, MaximusPreampTuning tuning = {}) -> Harmonics {
        auto sound = dry;
        sound.fx.output_preamp = tuning;
        const auto y = run_engine(MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_PROFILE_GOD, x, &sound, SIZE_MAX, 0, 0, model);
        if (y.empty()) return {0, 0};
        const double fundamental = measure(y, 1000);
        return {db(measure(y, 2000) / fundamental), db(measure(y, 3000) / fundamental)};
    };
    // ECC82, ECC81 and ECC83 triodes saturate more and more; every tube colors the signal without crushing it.
    double previous = -200;
    for (int model = MAXIMUS_PREAMP_CLEAN; model < MAXIMUS_PREAMP_COUNT; ++model) {
        const auto [h2, h3] = harmonics(static_cast<MaximusPreampModel>(model));
        const bool rising = model > MAXIMUS_PREAMP_12AX7 || h3 > previous + 3;
        const bool good = model == MAXIMUS_PREAMP_CLEAN ? h2 < -80 && h3 < -80 : h2 > -66 && h2 < -14 && h3 > -60 && h3 < -10 && rising;
        std::printf("[%s Preamp %d] H2=%.1f dBc; H3=%.1f dBc\n", good ? "OK" : "FAIL", model, h2, h3);
        if (model <= MAXIMUS_PREAMP_12AX7) previous = h3;
        ok = ok && good;
    }
    const auto base = harmonics(MAXIMUS_PREAMP_12AX7);
    const auto soft = harmonics(MAXIMUS_PREAMP_12AX7, {-100, 0, 0, 0}), hot = harmonics(MAXIMUS_PREAMP_12AX7, {100, 0, 0, 0});
    const auto even = harmonics(MAXIMUS_PREAMP_12AX7, {0, 100, 0, 0}), odd = harmonics(MAXIMUS_PREAMP_12AX7, {0, -100, 0, 0});
    const bool tuned = soft.h3 < base.h3 - 6 && hot.h3 > base.h3 + 6 && even.h2 > base.h2 + 4 && odd.h2 < base.h2 - 20;
    std::printf("[%s Preamp settings] saturation x0.25/x1/x4: H3=%.1f/%.1f/%.1f dBc; bias x0/x1/x2: H2=%.1f/%.1f/%.1f dBc\n",
                tuned ? "OK" : "FAIL", soft.h3, base.h3, hot.h3, odd.h2, base.h2, even.h2);
    return ok && tuned;
}

// The optional preamp latency of 100 ms must delay an impulse by exactly 4800 frames, keep its amplitude within
// 0.1 dB, and leave less than -40 dB of residue away from the impulse (no smear or echo).
bool check_preamp_delay() {
    std::vector<float> x(2 * kFs, 0.0f);
    x[2 * 9600] = x[2 * 9600 + 1] = 0.25f;
    auto sound = maximus_eq::defaults;
    sound.ambience_percent = 0;
    auto peak = [](const std::vector<float>& y, size_t& at) {
        double best = 0;
        for (size_t n = 0; n < y.size() / 2; ++n)
            if (std::abs(y[2 * n]) > best) { best = std::abs(y[2 * n]); at = n; }
        return best;
    };
    const auto direct = run_engine(MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_PROFILE_FIDELITY, x, &sound);
    sound.fx.output_preamp.delay_ms = 100;
    const auto delayed = run_engine(MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_PROFILE_FIDELITY, x, &sound);
    if (direct.empty() || delayed.empty()) return false;
    size_t at0 = 0, at1 = 0;
    const double a0 = peak(direct, at0), a1 = peak(delayed, at1);
    double echo = 0;
    for (size_t n = 0; n < delayed.size() / 2; ++n)
        if (n + 480 < at1 || n > at1 + 480) echo = std::max(echo, static_cast<double>(std::abs(delayed[2 * n])));
    const bool ok = at1 == at0 + kFs / 10 && std::abs(db(a1 / a0)) < .1 && db(echo / a1) < -40;
    std::printf("[%s Preamp latency] 100 ms: impulse at %zu instead of %zu (%+.2f dB), residue outside the impulse %.1f dB\n",
                ok ? "OK" : "FAIL", at1, at0, db(a1 / a0), db(echo / a1));
    return ok;
}

// GOD profile placement, in headphones, speakers and transaural modes: a 3 kHz source in the left, the center or the
// right channel must stay there (left/right balance above +3 dB, about 0 dB (under 0.2) and below -3 dB), with a left
// and right that mirror each other within 0.3 dB.
bool check_god_positions() {
    auto dry = maximus_eq::defaults;
    dry.ambience_percent = 0;
    std::vector<float> x(kFs * 2);
    for (auto mode : {MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_OUTPUT_TRANSAURAL}) {
        double balance[3]{};
        for (int position = 0; position < 3; ++position) {
            for (size_t i = 0; i < kFs; ++i) {
                const float v = static_cast<float>(.06 * std::sin(2 * kPi * 3000 * i / kFs));
                x[2*i] = position == 2 ? 0 : v;
                x[2*i+1] = position == 0 ? 0 : v;
            }
            const auto y = run_engine(mode, MAXIMUS_PROFILE_GOD, x, &dry);
            if (y.empty()) return false;
            const auto left = tone(y, 1, 0, 24000, 19200, 3000);
            const auto right = tone(y, 0, 1, 24000, 19200, 3000);
            if (std::max(left, right) < .02) return false;
            balance[position] = db(left) - db(right);
        }
        const bool ok = balance[0] > 3 && balance[2] < -3 && std::abs(balance[1]) < .2 &&
                        std::abs(balance[0] + balance[2]) < .3;
        std::printf("[%s GOD placement mode %d] L/R for left, center, right source: %+.2f / %+.2f / %+.2f dB\n",
                    ok ? "OK" : "FAIL", mode, balance[0], balance[1], balance[2]);
        if (!ok) return false;
    }
    return true;
}

// Delay (samples) of the right channel behind the left one around the left peak at frame `peak`, by cross-correlation.
int interaural_lag(const std::vector<float>& y, size_t peak) {
    int lag = 0;
    double best = -1.0;
    for (int tau = -40; tau <= 40; ++tau) {
        double c = 0.0;
        for (size_t n = peak - 32; n < peak - 32 + 192; ++n) {
            const size_t m = static_cast<size_t>(static_cast<long long>(n) + tau);
            c += double(y[2 * n]) * y[2 * m + 1];
        }
        if (std::abs(c) > best) { best = std::abs(c); lag = tau; }
    }
    return lag;
}

// Headphones: a left impulse must reach the right ear with the interaural delay of a 30 deg speaker
// (10 to 15 samples) and a 6 to 25 dB treble level difference (plain separated stereo gives over 40 dB).
bool check_binaural_cues() {
    std::vector<float> x(2 * 9600, 0.0f);
    x[2 * 4800] = 0.25f;
    const auto y = run_engine(MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_PROFILE_FIDELITY, x);
    if (y.empty()) return false;
    size_t pl = 4800;
    for (size_t n = 4800; n < 5280; ++n)
        if (std::abs(y[2 * n]) > std::abs(y[2 * pl])) pl = n;
    const size_t w0 = pl - 32, wn = 192;
    const int lag = interaural_lag(y, pl);
    double el = 0.0, er = 0.0;
    for (size_t n = w0 + 1; n < w0 + wn; ++n) {
        const double dl = double(y[2 * n]) - y[2 * (n - 1)], dr = double(y[2 * n + 1]) - y[2 * (n - 1) + 1];
        el += dl * dl;
        er += dr * dr;
    }
    const double ild = 10.0 * std::log10(el / std::max(er, 1e-30));
    const bool ok = lag >= 10 && lag <= 15 && ild > 6.0 && ild < 25.0;
    std::printf("[%s Headphones] ITD=%d samples | treble ILD=%.1f dB\n", ok ? "OK" : "FAIL", lag, ild);
    return ok;
}

// Immersion profile in the given mode (called for speakers and transaural) fed with a noise at 0.98 of full scale: the
// output must never exceed the ceiling of -1 dBTP, that is 0.8913 linear (plus 1e-4 of rounding).
bool check_limiter(MaximusOutputMode mode, const char* name) {
    std::vector<float> x(2 * kFs);
    uint32_t s = 12345u;
    for (auto& v : x) {
        s = s * 1664525u + 1013904223u;
        v = 0.98f * (static_cast<float>(s >> 8) * (2.0f / 16777216.0f) - 1.0f);
    }
    const auto y = run_engine(mode, MAXIMUS_PROFILE_IMMERSION, x);
    if (y.empty()) return false;
    float peak = 0.0f;
    for (float v : y) peak = std::max(peak, std::abs(v));
    const bool ok = peak <= 0.8913f + 1e-4f;
    std::printf("[%s Limiter %s] peak=%.4f (ceiling 0.8913)\n", ok ? "OK" : "FAIL", name, peak);
    return ok;
}

// True peak (inter-sample) limiting of a full scale mono sine: the output sampled 4 times faster, rebuilt from the
// measured amplitude and phase, must stay below the -1 dBTP ceiling (0.8912509, +0.001), and the measured amplitude
// below 1.05 times the ceiling. Frequencies near Nyquist at odd phases are where the sample peaks hide the true peak.
bool check_inter_sample_limiter(double frequency, double phase) {
    constexpr uint32_t sampleRate = 48000;
    constexpr uint32_t blockFrames = 256;
    constexpr double ceiling = 0.8912509381;
    MaximusConfig config{};
    config.sample_rate = sampleRate;
    config.max_block_frames = blockFrames;
    config.output_mode = MAXIMUS_OUTPUT_SPEAKERS;
    config.profile = MAXIMUS_PROFILE_FIDELITY;
    config.true_peak_limit_db = -1.0f;
    config.channels = 1;
    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> engine(maximus_create(&config), maximus_destroy);
    if (!engine) return false;

    std::vector<float> input(blockFrames), output(blockFrames);
    constexpr uint32_t totalBlocks = 200;
    constexpr uint32_t measureFrom = totalBlocks * blockFrames / 2;
    double cosine = 0.0, sine = 0.0;
    uint32_t samples = 0;
    for (uint32_t block = 0; block < totalBlocks; ++block) {
        for (uint32_t frame = 0; frame < blockFrames; ++frame) {
            const uint32_t index = block * blockFrames + frame;
            const double angle = 2.0 * kPi * frequency * index / sampleRate + phase;
            input[frame] = static_cast<float>(std::sin(angle));
        }
        if (maximus_process_f32(engine.get(), input.data(), output.data(), blockFrames) != 0) return false;
        for (uint32_t frame = 0; frame < blockFrames; ++frame) {
            const uint32_t index = block * blockFrames + frame;
            if (index < measureFrom) continue;
            const double angle = 2.0 * kPi * frequency * index / sampleRate;
            cosine += output[frame] * std::cos(angle);
            sine += output[frame] * std::sin(angle);
            ++samples;
        }
    }

    const double reconstructedPeak = 2.0 * std::hypot(cosine, sine) / samples;
    const double outputPhase = std::atan2(cosine, sine);
    double fourTimesPeak = 0.0;
    for (uint32_t i = 0; i < 128; ++i) {
        const double time = measureFrom + static_cast<double>(i) / 4.0;
        const double angle = 2.0 * kPi * frequency * time / sampleRate + outputPhase;
        fourTimesPeak = std::max(fourTimesPeak, std::abs(reconstructedPeak * std::sin(angle)));
    }
    const bool ok = std::isfinite(reconstructedPeak) && fourTimesPeak <= ceiling + 0.001 &&
                    reconstructedPeak <= ceiling * 1.05;
    std::printf("[%s Inter-sample limiter] %.0f Hz, phase %.0f deg: 4x peak=%.4f, continuous peak=%.4f (ceiling %.4f)\n",
                ok ? "OK" : "FAIL", frequency, phase * 180.0 / kPi, fourTimesPeak,
                reconstructedPeak, ceiling);
    return ok;
}

// Mid and side tones are processed together (same AGC gain); gaps are averaged over three pairs
// to smooth the comb filtering from the virtual room reflections.
constexpr double kMidTones[3] = {600.0, 1000.0, 1400.0}, kSideTones[3] = {700.0, 1100.0, 1500.0};

// 0.7 s stereo signal: the three mid tones identical in both channels (0.08 each) and the three side tones in opposite
// phase (0.04 each), so that mid and side can be told apart again from the output.
std::vector<float> transaural_input() {
    const size_t frames = 33600;
    std::vector<float> x(2 * frames);
    for (size_t n = 0; n < frames; ++n) {
        const double t = static_cast<double>(n) / kFs;
        double m = 0.0, sd = 0.0;
        for (int k = 0; k < 3; ++k) {
            m += 0.08 * std::sin(2.0 * kPi * kMidTones[k] * t);
            sd += 0.04 * std::sin(2.0 * kPi * kSideTones[k] * t);
        }
        x[2 * n] = static_cast<float>(m + sd);
        x[2 * n + 1] = static_cast<float>(m - sd);
    }
    return x;
}

// Mean over the three tone pairs of the side level minus the mid level in dB, relative to the input levels
// (so 0 dB means the side/mid balance is unchanged), measured on 9600 frames after 0.5 s.
double transaural_side_gap(const std::vector<float>& y) {
    double rel = 0.0;
    for (int k = 0; k < 3; ++k)
        rel += (db(tone(y, 0.5, -0.5, 24000, 9600, kSideTones[k]) / 0.04) -
                db(tone(y, 0.5, 0.5, 24000, 9600, kMidTones[k]) / 0.08)) / 3.0;
    return rel;
}

// Transaural (two speakers, crosstalk cancelled): the side content must come out 4 to 15 dB above the mid content
// between 600 and 1500 Hz. Below 4 dB the widening is lost, above 15 dB the sides would swamp the center.
bool check_transaural_side() {
    const auto y = run_engine(MAXIMUS_OUTPUT_TRANSAURAL, MAXIMUS_PROFILE_IMMERSION, transaural_input());
    if (y.empty()) return false;
    const double rel = transaural_side_gap(y);
    const bool ok = rel > 4.0 && rel < 15.0;
    std::printf("[%s Transaural] side/mid 600-1500 Hz = %+.1f dB\n", ok ? "OK" : "FAIL", rel);
    return ok;
}

// The Dialogue profile must lift the voice band relative to the bass: the 2.5 kHz over 100 Hz level difference must be
// more than 4 dB higher than with the Fidelity profile on the same signal.
// Two simultaneous tones (voice 2.5 kHz, bass 100 Hz) so the AGC applies the same gain to both.
bool check_dialogue() {
    const size_t frames = 33600;
    std::vector<float> x(2 * frames);
    for (size_t n = 0; n < frames; ++n) {
        const double t = static_cast<double>(n) / kFs;
        const float v = static_cast<float>(0.15 * std::sin(2.0 * kPi * 100.0 * t) + 0.15 * std::sin(2.0 * kPi * 2500.0 * t));
        x[2 * n] = x[2 * n + 1] = v;
    }
    double tilt[2] = {0.0, 0.0};
    const MaximusContentProfile prof[2] = {MAXIMUS_PROFILE_FIDELITY, MAXIMUS_PROFILE_DIALOGUE};
    for (int i = 0; i < 2; ++i) {
        const auto y = run_engine(MAXIMUS_OUTPUT_SPEAKERS, prof[i], x);
        if (y.empty()) return false;
        tilt[i] = db(tone(y, 0.5, 0.5, 24000, 9600, 2500.0)) - db(tone(y, 0.5, 0.5, 24000, 9600, 100.0));
    }
    const bool ok = tilt[1] - tilt[0] > 4.0;
    std::printf("[%s Dialogue] voice/bass: Fidelity %+.1f dB, Dialogue %+.1f dB\n", ok ? "OK" : "FAIL",
                tilt[0], tilt[1]);
    return ok;
}

// The user equalizer with 8, 16, 24 and 32 bands: a curve of +6 dB below 160 Hz, -6 dB from 400 Hz to 3 kHz and +4 dB
// above 5 kHz must be reproduced within 0.5 dB at 50 Hz, 1 kHz, 10 kHz and 20 kHz (top of the range), and
// once the settings are reset to the defaults while playing the output must again equal the untouched render bit for
// bit after the transition. Then a single +9 dB band must peak within 0.3 dB at its center, and the 16-band filter
// must be narrower than the 8-band one (compared at 0.47 octave from the center, 2 dB or more apart).
bool check_user_sound() {
    constexpr size_t frames = 49152;
    const double f8 = maximus_eq::band_hz(5, 8), f16 = maximus_eq::band_hz(10, 16); // 2.78 kHz and 2 kHz: band centers
    const double freqs[] = {50, 1000, f16, f8, 10000, 20000};
    std::vector<float> x(frames * 2);
    for (size_t n = 0; n < frames; ++n) {
        double v = 0;
        for (double hz : freqs) v += 0.025 * std::sin(2 * kPi * hz * n / kFs);
        x[2*n] = x[2*n+1] = static_cast<float>(v);
    }
    const auto run = [&](const MaximusSoundSettings* s, size_t bypass = SIZE_MAX) {
        return run_engine(MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_PROFILE_FIDELITY, x, s, bypass);
    };
    const auto base = run(nullptr);
    if (base.empty()) return false;
    const auto response = [&](const std::vector<float>& y, double hz, size_t at = 12000) {
        return db(tone(y, 1, 0, at, 9600, hz) / tone(base, 1, 0, at, 9600, hz));
    };
    bool ok = true;
    for (const int bands : {8, 16, 24, 32}) {
        auto sound = maximus_eq::defaults;
        sound.eq = {1, bands, {}};
        for (int i = 0; i < bands; ++i) {
            const double hz = maximus_eq::band_hz(i, bands);
            sound.eq.gain_tenths[i] = static_cast<int16_t>(hz < 160 ? 60 : hz > 400 && hz < 3000 ? -60 : hz > 5000 ? 40 : 0);
        }
        const auto simple = run(&sound, 24576);
        if (simple.empty()) return false;
        const double bass = response(simple, 50), mid = response(simple, 1000), treble = response(simple, 10000);
        const double last = response(simple, 20000);
        const bool bypass = std::equal(simple.begin() + 2 * 36000, simple.end(), base.begin() + 2 * 36000);
        const bool shelf = std::abs(bass - 6) < 0.5 && std::abs(mid + 6) < 0.5 && std::abs(treble - 4) < 0.5 &&
                           std::abs(last - 4) < 0.5 && bypass;
        std::printf("[%s EQ %d bands] bass=%+.2f mids=%+.2f treble=%+.2f last (20 kHz)=%+.2f dB; exact bypass=%d\n",
                    shelf ? "OK" : "FAIL", bands, bass, mid, treble, last, bypass);
        ok = ok && shelf;
    }
    auto sound = maximus_eq::defaults;
    sound.eq = {1, 8, {}};
    sound.eq.gain_tenths[5] = 90;
    const auto wide = run(&sound);
    sound.eq = {1, 16, {}};
    sound.eq.gain_tenths[10] = 90;
    const auto narrow = run(&sound);
    if (narrow.empty() || wide.empty()) return false;
    // At 0.47 octave from the center: the 2/3-octave band (16) is more selective than the 1.4-octave band (8).
    const double c8 = response(wide, f8), c16 = response(narrow, f16), edge = response(narrow, f8),
                 broad = response(wide, f16);
    const bool param = std::abs(c8 - 9) < 0.3 && std::abs(c16 - 9) < 0.3 && broad > edge + 2;
    std::printf("[%s EQ 8/16 bands] centers %+.2f / %+.2f dB; at 0.47 octave: 16 bands=%+.2f, 8 bands=%+.2f dB\n",
                param ? "OK" : "FAIL", c8, c16, edge, broad);
    return ok && param;
}

// Output effects of the sound settings, one at a time on a mid/side signal: the output gain (+6 dB within 0.1 dB), the
// pitch shift (plus or minus an octave, the shifted tone more than 35 dB above the original frequency), the width at 0
// percent (side content at least 10 dB lower) and the room ambience at 180 percent (a reverberant tail after an impulse,
// while with ambience 0 the tail energy stays under 0.1 percent of it).
bool check_effects() {
    std::vector<float> x(kFs * 2);
    for (size_t n = 0; n < kFs; ++n) {
        const double t = static_cast<double>(n) / kFs;
        const double center = 0.05 * std::sin(2 * kPi * 500 * t);
        const double side = 0.02 * std::sin(2 * kPi * 2000 * t);
        x[2*n] = static_cast<float>(center + side);
        x[2*n+1] = static_cast<float>(center - side);
    }
    auto sound = maximus_eq::defaults;
    const auto run = [&] { return run_engine(MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_PROFILE_FIDELITY, x, &sound); };
    const auto baseline = run();
    sound.output_gain_db = 6;
    const auto gain = run();
    sound.output_pitch = 12;
    const auto up = run();
    sound.output_pitch = -12;
    const auto down = run();
    sound = maximus_eq::defaults;
    sound.width_percent = 0;
    sound.ambience_percent = 0;
    const auto center = run();
    sound = maximus_eq::defaults;
    sound.ambience = 3;
    sound.ambience_percent = 180;
    const auto hall = run();
    if (baseline.empty() || gain.empty() || up.empty() || down.empty() || center.empty() || hall.empty()) return false;
    const auto at = [](const std::vector<float>& y, double hz) { return tone(y, 0.5, 0.5, 24000, 19200, hz); };
    const double preamp = db(at(gain, 500) / at(baseline, 500));
    const double octaveUp = db(at(up, 1000) / at(up, 500)), octaveDown = db(at(down, 250) / at(down, 500));
    const double sideChange = db(tone(center, 0.5, -0.5, 24000, 19200, 2000) /
                                 tone(baseline, 0.5, -0.5, 24000, 19200, 2000));
    const auto tail = [&](int roomPercent) {
        std::fill(x.begin(), x.end(), 0.0f);
        x[9600] = x[9601] = 0.1f;
        sound.ambience_percent = roomPercent;
        const auto impulse = run();
        double energy = 0.0;
        for (size_t i = 2*9600; i < impulse.size(); ++i) energy += impulse[i] * impulse[i];
        return energy;
    };
    const auto dry = tail(0), wet = tail(180);
    const bool ok = std::abs(preamp - 6) < 0.1 && octaveUp > 35 && octaveDown > 35 &&
                    sideChange < -10 && wet > 1e-8 && dry < 0.001 * wet;
    std::printf("[%s Effects] preamp=%+.2f dB; octaves +/-: %.1f/%.1f dB above the original; "
                "width 0%%=%+.1f dB side; dry/room tail=%.2g/%.2g\n",
                ok ? "OK" : "FAIL", preamp, octaveUp, octaveDown, sideChange, dry, wet);
    return ok;
}

// The seven effect rack effects (distortion, lo-fi, phaser, flanger, chorus, tremolo, echo). Effects set on the mic
// side only, or with every amount at 0, must leave the output identical to the dry render. Each effect alone at amount
// 60 and color 50 must audibly change the output (difference above -20 dB relative to the signal) with finite samples
// that never exceed full scale. The echo must come back after 60 ms times the square root of 20 (268 ms) within 48
// samples (1 ms).
bool check_effect_rack() {
    std::vector<float> x(kFs * 2);
    for (size_t n = 0; n < kFs; ++n) {
        const double t = static_cast<double>(n) / kFs, high = 0.05 * std::sin(2 * kPi * 3000 * t);
        x[2*n] = static_cast<float>(0.1 * std::sin(2 * kPi * 440 * t) + high);
        x[2*n+1] = static_cast<float>(0.1 * std::sin(2 * kPi * 554 * t) + high);
    }
    auto sound = maximus_eq::defaults;
    const auto run = [&] { return run_engine(MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_PROFILE_FIDELITY, x, &sound); };
    const auto base = run();
    sound.fx.input_mask = maximus_eq::kEffectMask;
    std::fill_n(sound.fx.amount, MAXIMUS_FX_COUNT, 80);
    const bool microOnly = !base.empty() && run() == base;
    sound.fx = {};
    sound.fx.output_mask = maximus_eq::kEffectMask;
    const bool idle = run() == base;
    bool ok = microOnly && idle;
    std::printf("[%s Rack] mic only: output identical=%d; amounts at 0: identical=%d\n",
                ok ? "OK" : "FAIL", microOnly, idle);
    constexpr const char* names[MAXIMUS_FX_COUNT] = {"distortion", "lo-fi", "phaser", "flanger", "chorus", "tremolo", "echo"};
    for (int i = 0; i < MAXIMUS_FX_COUNT; ++i) {
        sound.fx = {};
        sound.fx.output_mask = static_cast<uint8_t>(1u << i);
        sound.fx.amount[i] = 60;
        sound.fx.color[i] = 50;
        const auto y = run();
        bool bounded = y.size() == base.size();
        double diff = 0, ref = 0;
        for (size_t k = 2 * 12000; bounded && k < y.size(); ++k) {
            bounded = std::isfinite(y[k]) && std::abs(y[k]) <= 1.0f;
            diff += (y[k] - base[k]) * (y[k] - base[k]);
            ref += base[k] * base[k];
        }
        const double change = 10 * std::log10(std::max(diff, 1e-30) / ref);
        const bool audible = bounded && change > -20;
        std::printf("[%s Rack %s] difference from the dry output=%+.1f dB, bounded=%d\n",
                    audible ? "OK" : "FAIL", names[i], change, bounded);
        ok = ok && audible;
    }
    // Echo: first repeat at 60 ms x 20^setting (268 ms at 50%).
    std::fill(x.begin(), x.end(), 0.0f);
    x[2 * 4800] = x[2 * 4800 + 1] = 0.5f;
    sound.fx = {};
    const auto dry = run();
    sound.fx.output_mask = 1u << MAXIMUS_FX_ECHO;
    sound.fx.amount[MAXIMUS_FX_ECHO] = sound.fx.color[MAXIMUS_FX_ECHO] = 50;
    const auto wet = run();
    if (dry.empty() || wet.empty()) return false;
    size_t direct = 0, repeat = 0;
    for (size_t k = 0; k < dry.size() / 2; ++k) {
        if (std::abs(dry[2*k]) > std::abs(dry[2*direct])) direct = k;
        if (std::abs(wet[2*k] - dry[2*k]) > std::abs(wet[2*repeat] - dry[2*repeat])) repeat = k;
    }
    const double expected = 0.060 * std::sqrt(20.0) * kFs, lag = static_cast<double>(repeat) - static_cast<double>(direct);
    const bool timed = std::abs(lag - expected) <= 48;
    std::printf("[%s Rack echo] repeat at %.1f ms (expected %.1f ms)\n", timed ? "OK" : "FAIL",
                1000 * lag / kFs, 1000 * expected / kFs);
    return ok && timed;
}

// Non-stereo layouts (mono, front center plus LFE, 5.1, 7.1) through the interleaved f32 path. Per layout: with default
// settings the output is the input delayed by the 65 frame limiter lookahead, bit for bit, and the stereo-only call is
// refused; a NaN is neutralized (zeros for that frame, watchdog counted); a 16-band EQ gives +12 dB at 2 kHz on every
// channel within 0.5 dB; a signal on the last channel only never leaks to the others (they stay exactly 0) even
// through the tube and the EQ; a loud noise is held under the ceiling of 0.8913 without being silenced.
bool check_multichannel() {
    struct Layout { const char* name; uint32_t channels, mask; };
    const Layout layouts[] = {{"mono", 1, 0x4}, {"FC+LFE", 2, 0xC}, {"5.1", 6, 0x3F}, {"7.1", 8, 0x63F}};
    MaximusSoundSettings boost = maximus_eq::defaults;
    boost.eq.enabled = 1;
    boost.eq.bands = 16;
    std::fill(std::begin(boost.eq.gain_tenths), std::end(boost.eq.gain_tenths), int16_t{0});
    boost.eq.gain_tenths[10] = 120;
    constexpr size_t frames = kFs / 2;
    bool ok = true;
    for (const auto& layout : layouts) {
        const uint32_t ch = layout.channels;
        MaximusConfig c{};
        c.sample_rate = kFs;
        c.max_block_frames = 256;
        c.output_mode = MAXIMUS_OUTPUT_BINAURAL;
        c.profile = MAXIMUS_PROFILE_GOD;
        c.true_peak_limit_db = -1.0f;
        c.real_room_rt60_s = 0.35f;
        c.sensor_uncertainty = 0.08f;
        c.channels = ch;
        c.channel_mask = layout.mask;
        uint32_t latency = 0, watchdog = 0;
        int32_t stereo = 0;
        const auto run = [&](const std::vector<float>& x, const MaximusSoundSettings* sound, MaximusPreampModel model,
                             bool inPlace) -> std::vector<float> {
            std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> e(maximus_create(&c), maximus_destroy);
            if (!e || maximus_set_preamp_model(e.get(), model) != 0) return {};
            if (sound && maximus_set_sound_settings(e.get(), sound) != 0) return {};
            std::vector<float> y = inPlace ? x : std::vector<float>(x.size(), 0.0f);
            stereo = maximus_process_stereo_f32(e.get(), x.data(), y.data(), 1);
            latency = maximus_get_latency_frames(e.get());
            for (size_t f = 0; f < frames; f += 256) {
                const uint32_t n = static_cast<uint32_t>(std::min<size_t>(256, frames - f));
                const float* src = (inPlace ? y.data() : x.data()) + f * ch;
                if (maximus_process_f32(e.get(), src, y.data() + f * ch, n) != 0) return {};
            }
            MaximusTelemetry t{};
            maximus_get_telemetry(e.get(), &t);
            watchdog = t.watchdog_triggers;
            return y;
        };
        const auto amplitude = [&](const std::vector<float>& y, uint32_t k, double hz) {
            double re = 0.0, im = 0.0;
            for (size_t i = 4800; i < frames; ++i) {
                const double ph = 2.0 * kPi * hz * static_cast<double>(i) / kFs;
                re += y[i * ch + k] * std::cos(ph);
                im -= y[i * ch + k] * std::sin(ph);
            }
            return 2.0 * std::sqrt(re * re + im * im) / static_cast<double>(frames - 4800);
        };

        std::vector<float> x(frames * ch);
        for (size_t i = 0; i < frames; ++i)
            for (uint32_t k = 0; k < ch; ++k)
                x[i * ch + k] = static_cast<float>(0.2 * std::sin(2.0 * kPi * (300.0 + 150.0 * k) * i / kFs));
        auto y = run(x, nullptr, MAXIMUS_PREAMP_CLEAN, true);
        bool exact = !y.empty() && latency == 65 && stereo == -1;
        for (size_t i = latency; exact && i < frames; ++i)
            for (uint32_t k = 0; exact && k < ch; ++k) exact = y[i * ch + k] == x[(i - latency) * ch + k];

        x[3000 * ch + ch - 1] = std::numeric_limits<float>::quiet_NaN();
        y = run(x, nullptr, MAXIMUS_PREAMP_CLEAN, false);
        bool nan = !y.empty() && watchdog >= 1;
        for (size_t i = 0; nan && i < y.size(); ++i) nan = std::isfinite(y[i]) && (i / ch != 3000 || y[i] == 0.0f);

        for (size_t i = 0; i < frames; ++i)
            for (uint32_t k = 0; k < ch; ++k) x[i * ch + k] = static_cast<float>(0.05 * std::sin(2.0 * kPi * 2000.0 * i / kFs));
        y = run(x, &boost, MAXIMUS_PREAMP_CLEAN, false);
        double lo = 1e9, hi = -1e9;
        for (uint32_t k = 0; !y.empty() && k < ch; ++k) {
            const double gain = db(amplitude(y, k, 2000.0) / 0.05);
            lo = std::min(lo, gain);
            hi = std::max(hi, gain);
        }
        const bool eq = !y.empty() && lo > 11.5 && hi < 12.5;

        std::fill(x.begin(), x.end(), 0.0f);
        for (size_t i = 1000; i < 2000; ++i) x[i * ch + ch - 1] = static_cast<float>(0.3 * std::sin(2.0 * kPi * 2000.0 * i / kFs));
        y = run(x, &boost, MAXIMUS_PREAMP_12AX7, false);
        double burst = 0.0;
        bool isolated = !y.empty();
        for (size_t i = 0; isolated && i < frames; ++i) {
            for (uint32_t k = 0; isolated && k + 1 < ch; ++k) isolated = y[i * ch + k] == 0.0f;
            if (i < 1000 + latency) isolated = isolated && y[i * ch + ch - 1] == 0.0f;
            else burst = std::max(burst, static_cast<double>(std::abs(y[i * ch + ch - 1])));
        }
        isolated = isolated && burst > 0.5;

        uint32_t seed = 12345;
        for (auto& v : x) {
            seed = seed * 1664525u + 1013904223u;
            v = 3.0f * (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f);
        }
        y = run(x, nullptr, MAXIMUS_PREAMP_CLEAN, false);
        float peak = y.empty() ? 9.0f : 0.0f;
        for (float v : y) peak = std::max(peak, std::abs(v));
        const bool limited = peak <= 0.8913f && peak > 0.5f;

        const bool good = exact && nan && eq && isolated && limited;
        std::printf("[%s Multichannel %s] transparent in place=%d (latency %u, stereo API %d); NaN neutralized=%d; "
                    "EQ 2 kHz=%+.2f..%+.2f dB; isolation=%d; peak=%.4f\n",
                    good ? "OK" : "FAIL", layout.name, exact, latency, stereo, nan, lo, hi, isolated, peak);
        ok = ok && good;
    }
    return ok;
}

// Bit-exact reference renders of the original modes and ambiences: noise, loud noise, silence, impulses and a
// triangle wave built from integers only (no libm), with head and sound changes during the render.
// Order-dependent 64 bit hash of the raw bit patterns of the samples, so that any change of one bit shows.
struct Golden {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    void add(const float* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            uint32_t u;
            std::memcpy(&u, p + i, sizeof u);
            h = (h ^ u) * 0xFF51AFD7ED558CCDull;
            h ^= h >> 29;
        }
    }
};

// Deterministic 0.5 s test signal built from integer generators only: 0 to 6000 frames of noise at 0.2, 6000 to 10000
// of loud noise at 0.95 (60 percent common to all channels so there is a center), silence until 13000, an impulse of
// 0.8 every 1000 frames on a rotating channel until 17000, then triangle waves of two different frequencies.
std::vector<float> golden_input(uint32_t channels) {
    constexpr size_t frames = 24000;
    std::vector<float> x(frames * channels, 0.0f);
    uint32_t s = 12345u, p0 = 0, p1 = 0;
    auto noise = [&] {
        s = s * 1664525u + 1013904223u;
        return static_cast<float>(static_cast<int32_t>(s)) * (1.0f / 2147483648.0f);
    };
    auto triangle = [](uint32_t phase) {
        return 2.0f * std::fabs(static_cast<float>(static_cast<int32_t>(phase)) * (1.0f / 2147483648.0f)) - 1.0f;
    };
    for (size_t f = 0; f < frames; ++f) {
        float* o = &x[f * channels];
        if (f < 10000) {
            const float gain = f < 6000 ? 0.2f : 0.95f, common = noise();
            for (uint32_t c = 0; c < channels; ++c) o[c] = gain * (0.6f * common + 0.4f * noise());
        } else if (f >= 13000 && f < 17000) {
            if (f % 1000 == 0) o[(f / 1000) % channels] = 0.8f;
        } else if (f >= 17000) {
            p0 += 0x01234567u;
            p1 += 0x017654abu;
            o[0] = 0.3f * triangle(p0);
            if (channels > 1) o[1] = 0.3f * triangle(p1);
        }
    }
    return x;
}

// Hash of the whole stereo render of golden_input for one profile, mode and ambience, with block sizes cycling through
// 256, 300, 512, 480, 192 and 333 frames so that block boundaries cannot matter. Head poses, a retune of ambience
// percentage, width and real room reverberation always happen at fixed frames; with switching, the mode, the profile
// and the spatial flag are also changed on a script. 0 means failure; clean tells that the watchdog stayed silent.
uint64_t golden_render(MaximusOutputMode mode, MaximusContentProfile profile, int ambience, bool switching, bool& clean) {
    static const std::vector<float> x = golden_input(2);
    MaximusConfig c{};
    c.sample_rate = kFs;
    c.max_block_frames = 512;
    c.output_mode = switching ? MAXIMUS_OUTPUT_BINAURAL : mode;
    c.profile = profile;
    c.true_peak_limit_db = -1.0f;
    c.real_room_rt60_s = 0.35f;
    c.sensor_uncertainty = 0.08f;
    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> e(maximus_create(&c), maximus_destroy);
    if (!e) return 0;
    auto sound = maximus_eq::defaults;
    sound.ambience = ambience;
    if (maximus_set_sound_settings(e.get(), &sound) != 0) return 0;
    static constexpr uint32_t sizes[] = {256, 300, 512, 480, 192, 333};
    std::vector<float> y(x.size());
    Golden g;
    bool pose1 = false, pose2 = false, retuned = false, pose3 = false;
    int step = 0;
    for (size_t f = 0, i = 0; f < x.size() / 2; ++i) {
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(sizes[i % 6], x.size() / 2 - f));
        if (switching) {
            static constexpr size_t at[] = {6000, 9000, 10500, 12000, 15000, 18000};
            if (step < 6 && f >= at[step]) {
                switch (step++) {
                case 0: maximus_set_mode(e.get(), MAXIMUS_OUTPUT_SPEAKERS, profile); break;
                case 1: maximus_set_spatial(e.get(), 0); break;
                case 2: maximus_set_spatial(e.get(), 1); break;
                case 3: maximus_set_mode(e.get(), MAXIMUS_OUTPUT_TRANSAURAL, profile); break;
                case 4: maximus_set_mode(e.get(), MAXIMUS_OUTPUT_TRANSAURAL, MAXIMUS_PROFILE_MUSIC); break;
                default: maximus_set_mode(e.get(), MAXIMUS_OUTPUT_BINAURAL, profile); break;
                }
            }
        }
        if (!pose1 && f >= 6000) { pose1 = true; maximus_set_head_pose(e.get(), 0.3f, -0.2f, 0.1f); }
        if (!retuned && f >= 12000) {
            retuned = true;
            sound.ambience_percent = 150;
            sound.width_percent = 70;
            if (maximus_set_sound_settings(e.get(), &sound) != 0) return 0;
            maximus_set_real_room_rt60(e.get(), 0.6f, 0.1f);
        }
        if (!pose2 && f >= 14000) { pose2 = true; maximus_set_head_pose(e.get(), -0.6f, 0.4f, 0.1f); }
        if (!pose3 && f >= 20000) { pose3 = true; maximus_set_head_pose(e.get(), 0.0f, 0.0f, 0.1f); }
        if (maximus_process_stereo_f32(e.get(), x.data() + 2 * f, y.data() + 2 * f, n) != 0) return 0;
        g.add(y.data() + 2 * f, 2 * static_cast<size_t>(n));
        f += n;
    }
    MaximusTelemetry t{};
    maximus_get_telemetry(e.get(), &t);
    clean = t.watchdog_triggers == 0;
    return g.h;
}

// The engine watchdog compares the duration of a block with its real time: on a loaded machine it can fire and
// switch to the safe blend, which is not deterministic. Such a render is repeated; 0 = failure.
template <class Render> uint64_t golden_stable(Render render) {
    for (int attempt = 0; attempt < 50; ++attempt) {
        bool clean = false;
        const uint64_t h = render(clean);
        if (h == 0 || clean) return h;
    }
    return 0;
}

// Same hash for the 6 channel (5.1) path: Cinema profile on speakers, blocks of 480 frames, default sound settings.
uint64_t golden_multichannel(bool& clean) {
    constexpr uint32_t channels = 6;
    static const std::vector<float> x = golden_input(channels);
    MaximusConfig c{};
    c.sample_rate = kFs;
    c.max_block_frames = 512;
    c.output_mode = MAXIMUS_OUTPUT_SPEAKERS;
    c.profile = MAXIMUS_PROFILE_CINEMA;
    c.true_peak_limit_db = -1.0f;
    c.real_room_rt60_s = 0.35f;
    c.sensor_uncertainty = 0.08f;
    c.channels = channels;
    c.channel_mask = 0x3F;
    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> e(maximus_create(&c), maximus_destroy);
    if (!e) return 0;
    std::vector<float> y(x.size());
    Golden g;
    for (size_t f = 0; f < x.size() / channels; f += 480) {
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(480, x.size() / channels - f));
        if (maximus_process_f32(e.get(), x.data() + channels * f, y.data() + channels * f, n) != 0) return 0;
        g.add(y.data() + channels * f, static_cast<size_t>(channels) * n);
    }
    MaximusTelemetry t{};
    maximus_get_telemetry(e.get(), &t);
    clean = t.watchdog_triggers == 0;
    return g.h;
}

// Expected hashes, indexed [profile][mode][ambience]. A mismatch means the output of the engine changed: an intended
// DSP change must regenerate the tables, anything else is a regression of the original behavior.
// Hashes of the engine as it was before output modes 3..7 and ambiences 4..11 existed (profile, mode 0..2,
// ambience 0..3). They depend on the compiler and floating-point settings of the build that produced them.
constexpr uint64_t kGolden[MAXIMUS_PROFILE_COUNT][3][4] = {
    {{0x35941055CDCF1DBFull, 0x98255CFF102C38D8ull, 0x600991C5632B3EEBull, 0x468B8EA14759A77Aull},
     {0xE0A96B2FA50C7D8Aull, 0x8C53765742E1E50Full, 0x40D549B857E4B08Dull, 0x77025B528CEC3E7Dull},
     {0x5845D1EBFAB6569Eull, 0xE851D28230691C4Bull, 0x1202301A670C1E3Cull, 0x93663B2C91B52B11ull}},
    {{0x3998B890E5B39CFCull, 0x326613650700AF5Aull, 0xDBD620B2C1E1B6D7ull, 0xB1AF707C4642929Aull},
     {0x29CA0A4720D5F157ull, 0xC0FE4943D6CFBC6Full, 0x8A35B11AA6E5321Bull, 0xB39056C78B2D9C0Dull},
     {0xD99DDF8A16A952A4ull, 0xB75D8353413298F2ull, 0xB88C2E1FCE1D7AC0ull, 0x369F4441E882C02Eull}},
    {{0x65F1DDBADAE913B7ull, 0xAEAF5B8E6E854DB6ull, 0xF14297894E12C802ull, 0xF467899D4B292FC7ull},
     {0xCF5AD25315F2CBEDull, 0xEC2400BB85BF8D3Cull, 0x407F07C32E2F40B2ull, 0x26DB794EF0ACE82Eull},
     {0x93627E440440CA76ull, 0xAA50976F140069F5ull, 0x2E05E35B2DC15C6Full, 0x3C5C61E33F570949ull}},
    {{0x3F00E053A8880258ull, 0x7764C78AD4197F35ull, 0x2C0CE715FC75D95Bull, 0x9641FE11CACD2791ull},
     {0xEE1376FA62265911ull, 0x15E7DC5F9620087Eull, 0xFE7AE66E8123915Full, 0xA7FA989C8D099468ull},
     {0xC289A193AF466A69ull, 0xA1D9CCEF9AB1F460ull, 0xA033B0512207B793ull, 0x3AD9F512C56914A8ull}},
    {{0xF5526872029A203Aull, 0x9D6D1E329E17C3FAull, 0x63F630459C45BE37ull, 0x505B5E8DA3C9B0B5ull},
     {0x243C0ACB15D8C0D3ull, 0xD6D1D093D9012CD5ull, 0x011759F86B2CA827ull, 0x053BD4A642F8159Full},
     {0x46A18077F29B1E64ull, 0xD39F55EBDDBA7E0Cull, 0xB8C43A65E4B0DA3Aull, 0xFF3DE9E2E44F2A3Dull}},
    {{0x2922B133D7E91793ull, 0xC360E5931E75B478ull, 0x5C9F95016F44A2A0ull, 0xF5BE39424E1B417Dull},
     {0x732A8A5D04AC616Bull, 0x303E75DEA85BDC8Aull, 0xF21E89BC30E19447ull, 0xDAF4B10A7F6A7552ull},
     {0x310888145FBF14AFull, 0x3B53D242A95EAEEAull, 0x0D1E6E864296F743ull, 0x7E61E7ABC19706E1ull}},
    {{0x50824C436B97A736ull, 0x0F74BD2C2BB0BB3Cull, 0x1ED5C3FE34F868AFull, 0x4AE5B7B96A0161BAull},
     {0xF8026CEDF7501568ull, 0x4C8F30DECA91647Full, 0xE7CD9FD1BC21EFE5ull, 0x0DE333D4F1AB6D8Dull},
     {0x6D669637E6843B78ull, 0x6680B4EEBB47663Eull, 0xAF0134BD82D2C6FFull, 0x6B2992363DA5633Full}},
    {{0x864A3DFA83BE06BBull, 0x99AE0A6E4D95ECC7ull, 0x0615A9A155C423D6ull, 0xB4AEE2B6A95949FAull},
     {0x127CE984AABF2135ull, 0x43949A7D608A6255ull, 0xD38C3A686081DE74ull, 0x499A8163427E4DF1ull},
     {0x4A9EDB24E209D45Cull, 0x75975239B47B1990ull, 0x02BB226568DB82AAull, 0x531BED81B810C0A3ull}},
    {{0xE7C33E8719F8ECCEull, 0x13BBD9525A4CB6CEull, 0x6E81146218EFD2F9ull, 0x47F95E39858A0815ull},
     {0xA3EF0549F21F76D5ull, 0x6A1596D08EDE2189ull, 0xE5CE8624ACDD886Aull, 0x12F41B6C42FA4F54ull},
     {0x1506A1AE002FE535ull, 0x982E573C3B764CB5ull, 0x2C8308221D1938ACull, 0x4A5E5E5E99104A7Bull}},
    {{0x746398F554A9C7D9ull, 0x1DD1BA4D59ECA598ull, 0x13F3D3CB979D1CC8ull, 0x014F62FB2F532F98ull},
     {0x23A091CBC798CC04ull, 0x57FAD52C3FB4CDB5ull, 0x7B872B9122578C73ull, 0x51B5CAA1953C10ACull},
     {0xC1894CB6D7A2BD96ull, 0x1FE23867B0D8264Aull, 0xCD38BC4CB1231DE6ull, 0xF1EA57CD70723C65ull}},
    {{0x058002A1C6874F09ull, 0x34306E310D3715A1ull, 0x9C551D730F28FCF7ull, 0xC0E4CECEDDD34559ull},
     {0x22458F47E9933559ull, 0xD95172C36B21FCF5ull, 0x90C8AF5CE12152CDull, 0x2037C561F0E978D1ull},
     {0xF0CD900A7FB93259ull, 0xAA88D07FB590E696ull, 0xA209F23C3661A4ABull, 0x682E047B04E89097ull}},
};
// Expected hash of the mode switching script of golden_render, per profile.
constexpr uint64_t kGoldenSwitch[MAXIMUS_PROFILE_COUNT] = {
    0xE6E8B1927C5AB3BEull, 0xA8291D786D272E98ull, 0x302DD6C0928B61ECull, 0x9A39F60E78548A42ull,
    0xF5BD8E311B4355E0ull, 0x36B4558D5FBC8982ull, 0x665506DE9DE238B9ull, 0x0629B28353394BC1ull,
    0xA7C1C471B8335FD5ull, 0x80472EF78E84152Cull, 0xE98AF62880FF76CCull};
// Expected hash of the 6 channel render.
constexpr uint64_t kGoldenMulti = 0x46C3BEE78DA99FB0ull;

// Replays every golden render (all profiles, the three original modes, ambiences 0 to 3, the switching script and the
// 6 channel render) and compares the hashes with the tables above. Each mismatch is printed with the hash obtained and
// the expected one, so that a deliberate change can be re-baselined.
bool check_golden() {
    int bad = 0, total = 0;
    auto compare = [&](uint64_t got, uint64_t expected, const char* what, int profile, int mode, int ambience) {
        ++total;
        if (got == expected) return;
        ++bad;
        std::printf("  mismatch %s profile %d mode %d ambience %d: got 0x%016llX, expected 0x%016llX\n", what,
                    profile, mode, ambience, static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(expected));
    };
    for (int p = 0; p < MAXIMUS_PROFILE_COUNT; ++p) {
        const auto profile = static_cast<MaximusContentProfile>(p);
        for (int m = 0; m < 3; ++m)
            for (int a = 0; a < 4; ++a)
                compare(golden_stable([&](bool& clean) {
                            return golden_render(static_cast<MaximusOutputMode>(m), profile, a, false, clean);
                        }),
                        kGolden[p][m][a], "render", p, m, a);
        compare(golden_stable([&](bool& clean) { return golden_render(MAXIMUS_OUTPUT_BINAURAL, profile, 2, true, clean); }),
                kGoldenSwitch[p], "mode switching", p, 0, 2);
    }
    compare(golden_stable([](bool& clean) { return golden_multichannel(clean); }), kGoldenMulti, "6 channels", 0, 1, 0);
    std::printf("[%s Original modes and ambiences] %d of %d renders are bit-identical to the original engine\n",
                bad == 0 ? "OK" : "FAIL", total - bad, total);
    return bad == 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// My room section: the user-measured room (MaximusRoom, MaximusRoomLayout) feeding the My room ambience.
// ---------------------------------------------------------------------------------------------------------------------

// My room: the engine takes the reverberation, the angles of the virtual speakers and the distances of the
// loudspeakers from the MaximusRoom of the user.
// Builds a room with the same absorption on its six surfaces; the speakers sit at the given distance and half angle
// (degrees) in front of the listener.
MaximusRoom uniform_room(float width, float depth, float height, float absorption, float distance, float halfAngleDeg) {
    const float all[MAXIMUS_ROOM_SURFACES] = {absorption, absorption, absorption, absorption, absorption, absorption};
    return maximus_room::Make(width, depth, height, all, distance, halfAngleDeg);
}

// The speaker slid along its line of sight: same angle, another distance.
MaximusRoom slid(MaximusRoom room, int speaker, float factor) {
    for (int axis = 0; axis < 3; ++axis)
        room.speaker_m[speaker][axis] =
            room.listener_m[axis] + factor * (room.speaker_m[speaker][axis] - room.listener_m[axis]);
    return room;
}

// Default sound settings with the given ambience and ambience percentage.
MaximusSoundSettings room_sound(int ambience, int percent) {
    auto sound = maximus_eq::defaults;
    sound.ambience = ambience;
    sound.ambience_percent = percent;
    return sound;
}

// run_engine with the given sound settings and an optional room, head straight ahead and a clean (no tube) preamp.
std::vector<float> render_room(MaximusOutputMode mode, MaximusContentProfile profile, const std::vector<float>& x,
                               const MaximusSoundSettings& sound, const MaximusRoom* room) {
    return run_engine(mode, profile, x, &sound, SIZE_MAX, 0.0f, 0.0f, MAXIMUS_PREAMP_CLEAN, room);
}

// Frame of the largest absolute sample of one channel (0 left, 1 right) in the half open range from to.
size_t peak_frame(const std::vector<float>& y, size_t channel, size_t from, size_t to) {
    size_t best = from;
    for (size_t n = from; n < to; ++n)
        if (std::abs(y[2 * n + channel]) > std::abs(y[2 * best + channel])) best = n;
    return best;
}

// Sum of the squares of both channels between two frames.
double energy_between(const std::vector<float>& y, size_t from, size_t to) {
    double energy = 0.0;
    for (size_t i = 2 * from; i < 2 * to && i < y.size(); ++i) energy += static_cast<double>(y[i]) * y[i];
    return energy;
}

// Largest absolute sample difference between two renders from frame from on; 1e9 when their sizes differ.
double largest_difference(const std::vector<float>& a, const std::vector<float>& b, size_t from) {
    if (a.size() != b.size()) return 1e9;
    double worst = 0.0;
    for (size_t i = 2 * from; i < a.size(); ++i) worst = std::max(worst, std::abs(static_cast<double>(a[i]) - b[i]));
    return worst;
}

// Largest difference between a and b once each 256-frame block of b is given the single gain that fits a best, in
// proportion to the peak of that block of b: what the loudness matching of the engine, which keeps a memory of the
// level it was fed, cannot explain.
double residual_without_gain(const std::vector<float>& a, const std::vector<float>& b, size_t from) {
    if (a.size() != b.size()) return 1e9;
    constexpr size_t block = 256;
    double worst = 0.0;
    for (size_t start = from - from % block; 2 * (start + block) <= b.size(); start += block) {
        double ab = 0.0, bb = 0.0, peak = 0.0;
        for (size_t i = 2 * start; i < 2 * (start + block); ++i) {
            ab += static_cast<double>(a[i]) * b[i];
            bb += static_cast<double>(b[i]) * b[i];
            peak = std::max(peak, std::abs(static_cast<double>(b[i])));
        }
        if (!(bb > 0.0)) return 1e9;
        const double gain = ab / bb;
        for (size_t i = 2 * start; i < 2 * (start + block); ++i)
            worst = std::max(worst, std::abs(a[i] - gain * b[i]) / peak);
    }
    return worst;
}

// Reverberation time from the backward-integrated energy of an impulse response (Schroeder): the time the decay takes
// from -5 to -25 dB, times three. 0 when the response does not decay that far.
double decay_time(const std::vector<float>& y, size_t from) {
    const size_t frames = y.size() / 2;
    std::vector<double> remaining(frames - from);
    double sum = 0.0;
    for (size_t i = frames; i-- > from;) {
        sum += static_cast<double>(y[2 * i]) * y[2 * i] + static_cast<double>(y[2 * i + 1]) * y[2 * i + 1];
        remaining[i - from] = sum;
    }
    const double minus5 = std::pow(10.0, -0.5), minus25 = std::pow(10.0, -2.5);
    size_t at5 = 0, at25 = 0;
    for (size_t i = 0; i < remaining.size() && !at25; ++i) {
        if (!at5 && remaining[i] <= remaining[0] * minus5) at5 = i;
        if (at5 && remaining[i] <= remaining[0] * minus25) at25 = i;
    }
    return at25 ? 3.0 * static_cast<double>(at25 - at5) / kFs : 0.0;
}

// Input validation of the My room API: NaN, zero height, a listener outside the room, non zero reserved bytes and an
// unknown version must all be rejected with -1 (a bad record from the studio never reaches the DSP), as must null
// pointers; a valid room is accepted.
bool check_room_contract() {
    MaximusConfig c{};
    c.sample_rate = kFs;
    c.max_block_frames = 256;
    c.output_mode = MAXIMUS_OUTPUT_BINAURAL;
    c.profile = MAXIMUS_PROFILE_IMMERSION;
    c.true_peak_limit_db = -1.0f;
    c.real_room_rt60_s = 0.35f;
    c.sensor_uncertainty = 0.08f;
    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> e(maximus_create(&c), maximus_destroy);
    if (!e) return false;
    const MaximusRoom good = maximus_room::Default();
    MaximusRoom bad[5] = {good, good, good, good, good};
    bad[0].width_m = std::numeric_limits<float>::quiet_NaN();
    bad[1].height_m = 0.0f;
    bad[2].listener_m[0] = bad[2].width_m + 1.0f;
    bad[3].reserved[3] = 1u;
    bad[4].version = 2u;
    int rejected = 0;
    for (const MaximusRoom& room : bad) rejected += maximus_set_room(e.get(), &room) == -1 ? 1 : 0;
    const bool ok = rejected == 5 && maximus_set_room(nullptr, &good) == -1 && maximus_set_room(e.get(), nullptr) == -1 &&
                    maximus_set_room(e.get(), &good) == 0;
    std::printf("[%s My room API] %d of 5 invalid rooms, a null engine and a null room are rejected; a valid room is accepted\n",
                ok ? "OK" : "FAIL", rejected);
    return ok;
}

// Speaker layout API: four malformed layouts (unknown layout, wrong speaker count, NaN position, reserved byte set) must
// be rejected, and a published 7.1.4 layout must drive the stereo room exactly like a room whose front left and front
// right speakers were moved to the same positions (output difference under 1e-6).
bool check_room_layout_contract() {
    MaximusConfig config{};
    config.sample_rate = kFs;
    config.max_block_frames = 256;
    config.output_mode = MAXIMUS_OUTPUT_BINAURAL;
    config.profile = MAXIMUS_PROFILE_IMMERSION;
    config.true_peak_limit_db = -1.0f;
    config.real_room_rt60_s = 0.35f;
    config.sensor_uncertainty = 0.08f;
    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> withLayout(maximus_create(&config), maximus_destroy);
    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> withRoomGeometry(maximus_create(&config), maximus_destroy);
    if (!withLayout || !withRoomGeometry) return false;

    MaximusRoom room = maximus_room::Default();
    MaximusRoomLayout layout{};
    maximus_room_layout::AutoPlace(layout, room, MAXIMUS_ROOM_LAYOUT_7_1_4);
    MaximusRoom expected = room;
    std::memcpy(expected.speaker_m[0], layout.speaker_m[0], sizeof(expected.speaker_m[0]));
    std::memcpy(expected.speaker_m[1], layout.speaker_m[1], sizeof(expected.speaker_m[1]));
    MaximusRoomLayout invalid[4] = {layout, layout, layout, layout};
    invalid[0].layout = MAXIMUS_ROOM_LAYOUT_COUNT;
    invalid[1].speaker_count--;
    invalid[2].speaker_m[0][0] = std::numeric_limits<float>::quiet_NaN();
    invalid[3].reserved[0] = 1;
    int rejected = 0;
    for (const auto& candidate : invalid)
        rejected += maximus_set_room_layout(withLayout.get(), &candidate) == -1 ? 1 : 0;

    MaximusSoundSettings sound = room_sound(MAXIMUS_AMBIENCE_MY_ROOM, 100);
    const bool configured =
        maximus_set_sound_settings(withLayout.get(), &sound) == 0 &&
        maximus_set_room(withLayout.get(), &room) == 0 &&
        maximus_set_room_layout(withLayout.get(), &layout) == 0 &&
        maximus_set_sound_settings(withRoomGeometry.get(), &sound) == 0 &&
        maximus_set_room(withRoomGeometry.get(), &expected) == 0 &&
        maximus_set_room_layout(nullptr, &layout) == -1 &&
        maximus_set_room_layout(withLayout.get(), nullptr) == -1;
    std::vector<float> input(2 * 4096), actual(input.size()), reference(input.size());
    for (size_t i = 0; i < input.size() / 2; ++i) {
        const float sample = static_cast<float>(0.12 * std::sin(2.0 * kPi * 440.0 * i / kFs));
        input[2 * i] = sample;
        input[2 * i + 1] = -sample * 0.7f;
    }
    bool processed = configured;
    for (size_t frame = 0; processed && frame < input.size() / 2; frame += 256) {
        processed = maximus_process_stereo_f32(withLayout.get(), input.data() + 2 * frame, actual.data() + 2 * frame, 256) == 0 &&
                    maximus_process_stereo_f32(withRoomGeometry.get(), input.data() + 2 * frame, reference.data() + 2 * frame, 256) == 0;
    }
    float difference = 0.0f;
    if (processed)
        for (size_t i = 0; i < actual.size(); ++i) difference = std::max(difference, std::fabs(actual[i] - reference[i]));
    const bool sameGeometry = processed && difference < 1e-6f;
    const bool ok = rejected == 4 && configured && sameGeometry;
    std::printf("[%s Room layout API] %d malformed layouts rejected; published FL/FR positions drive the stereo room geometry (max diff %.8f)\n",
                ok ? "OK" : "FAIL", rejected, difference);
    return ok;
}

// The decay follows the Eyring RT60 of the room, and a carpeted desk room leaves nothing of the tail that a large
// hard hall still has a second later.
bool check_room_reverb() {
    std::vector<float> x(2 * 4 * kFs, 0.0f);
    x[2 * 4800] = x[2 * 4800 + 1] = 0.2f;
    const auto sound = room_sound(MAXIMUS_AMBIENCE_MY_ROOM, 100);
    const float absorption[3] = {0.30f, 0.15f, 0.07f};
    double model[3], measured[3];
    bool tracks = true;
    for (int i = 0; i < 3; ++i) {
        const auto room = uniform_room(6.0f, 8.0f, 3.0f, absorption[i], 2.0f, 30.0f);
        const auto y = render_room(MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_PROFILE_FIDELITY, x, sound, &room);
        if (y.empty()) return false;
        model[i] = maximus_room::Rt60(room);
        measured[i] = decay_time(y, 4800 + 480);
        tracks = tracks && measured[i] > 0.6 * model[i] && measured[i] < 1.4 * model[i];
    }
    const auto desk = uniform_room(3.0f, 3.2f, 2.5f, 0.55f, 0.9f, 30.0f);
    const auto hall = uniform_room(12.0f, 18.0f, 6.0f, 0.05f, 4.0f, 30.0f);
    const auto dead = render_room(MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_PROFILE_FIDELITY, x, sound, &desk);
    const auto live = render_room(MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_PROFILE_FIDELITY, x, sound, &hall);
    if (dead.empty() || live.empty()) return false;
    const double deadTail = energy_between(dead, 4800 + 48000, 4800 + 96000);
    const double liveTail = energy_between(live, 4800 + 48000, 4800 + 96000);
    const bool ok = tracks && measured[0] < measured[1] && measured[1] < measured[2] && liveTail > 1e-6 &&
                    deadTail < 1e-3 * liveTail;
    std::printf("[%s My room reverberation] RT60 model/measured %.2f/%.2f, %.2f/%.2f, %.2f/%.2f s; "
                "tail energy 1-2 s after an impulse: desk %.2g, hall %.2g\n",
                ok ? "OK" : "FAIL", model[0], measured[0], model[1], measured[1], model[2], measured[2], deadTail,
                liveTail);
    return ok;
}

// Headphones: the virtual speakers take the angles, the distances and the height of the speakers of the room.
bool check_room_geometry() {
    std::vector<float> pulse(2 * 9600, 0.0f), hum(2 * kFs, 0.0f), voices(2 * kFs, 0.0f), scene(2 * kFs, 0.0f);
    pulse[2 * 4800] = 0.2f;
    for (size_t n = 0; n < kFs; ++n) {
        const double t = 2.0 * kPi * static_cast<double>(n) / kFs;
        hum[2 * n] = static_cast<float>(0.1 * std::sin(3000.0 * t));
        voices[2 * n] = static_cast<float>(0.05 * std::sin(3000.0 * t));
        voices[2 * n + 1] = static_cast<float>(0.05 * std::sin(5000.0 * t));
        scene[2 * n] = scene[2 * n + 1] =
            static_cast<float>(0.025 * (std::sin(3000.0 * t) + std::sin(5500.0 * t) + std::sin(9700.0 * t)));
    }
    const auto mine = room_sound(MAXIMUS_AMBIENCE_MY_ROOM, 0), original = room_sound(MAXIMUS_AMBIENCE_LIVING_ROOM, 0);
    const auto even = uniform_room(12.0f, 12.0f, 3.0f, 0.3f, 2.0f, 30.0f);
    const auto wide = uniform_room(12.0f, 12.0f, 3.0f, 0.3f, 2.0f, 60.0f);
    const auto skew = slid(even, 1, 0.6f);
    auto high = even, low = even;
    for (auto& speaker : high.speaker_m) speaker[2] += 0.8f;
    for (auto& speaker : low.speaker_m) speaker[2] -= 0.8f;
    const auto bin = [&](const std::vector<float>& x, const MaximusSoundSettings& sound, const MaximusRoom* room) {
        return render_room(MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_PROFILE_FIDELITY, x, sound, room);
    };

    // Angles: the 30 deg room is the original scene, a wider room widens the delay and the level difference.
    const auto h_original = bin(hum, original, nullptr), h_even = bin(hum, mine, &even), h_wide = bin(hum, mine, &wide);
    const auto p_original = bin(pulse, original, nullptr), p_even = bin(pulse, mine, &even), p_wide = bin(pulse, mine, &wide);
    if (h_original.empty() || h_even.empty() || h_wide.empty() || p_original.empty() || p_even.empty() || p_wide.empty())
        return false;
    const auto ild = [](const std::vector<float>& y) {
        return db(tone(y, 1, 0, 24000, 19200, 3000) / tone(y, 0, 1, 24000, 19200, 3000));
    };
    const auto lag = [](const std::vector<float>& y) { return interaural_lag(y, peak_frame(y, 0, 4800, 5280)); };
    const double same = largest_difference(h_original, h_even, 0);
    const bool angles = same < 1e-4 && lag(p_original) == lag(p_even) && lag(p_wide) >= lag(p_even) + 8 &&
                        ild(h_wide) > ild(h_even) + 1.0;

    // Distances: the farther speaker is heard later and quieter, the nearer one earlier and louder.
    const auto v_even = bin(voices, mine, &even), v_skew = bin(voices, mine, &skew), p_skew = bin(pulse, mine, &skew);
    if (v_even.empty() || v_skew.empty() || p_skew.empty()) return false;
    const double farther = maximus_room::SpeakerDistance(skew, 0), nearer = maximus_room::SpeakerDistance(skew, 1);
    const double wait = (farther - nearer) / 343.0 * kFs;
    const auto balance = [](const std::vector<float>& y) {
        return db(tone(y, 0, 1, 24000, 19200, 5000) / tone(y, 1, 0, 24000, 19200, 3000));
    };
    const double shift = static_cast<double>(peak_frame(p_skew, 0, 4800, 5800)) -
                         static_cast<double>(peak_frame(p_even, 0, 4800, 5800));
    const double louder = balance(v_skew) - balance(v_even), expected = 20.0 * std::log10(farther / nearer);
    const bool distances = std::abs(shift - wait) <= 3.0 && std::abs(louder - expected) < 0.6;

    // Height: speakers above the ears are heard from above, below the ears from below.
    const auto s_high = bin(scene, mine, &high), s_low = bin(scene, mine, &low);
    if (s_high.empty() || s_low.empty()) return false;
    const auto vertical = [](const std::vector<float>& y) {
        return db(tone(y, .5, .5, 24000, 19200, 9700) / tone(y, .5, .5, 24000, 19200, 5500));
    };
    const double contrast = vertical(s_low) - vertical(s_high);
    const bool heights = contrast > 1.0;

    const bool ok = angles && distances && heights;
    std::printf("[%s My room headphones] 30 deg room vs original scene: max difference %.1e, ITD %d/%d samples; "
                "60 deg room: ITD %d samples, ILD %+.1f dB (30 deg: %+.1f dB); "
                "right speaker %.2f m closer: left speaker %.1f samples later (expected %.1f), right %+.1f dB louder "
                "(expected %+.1f dB); raised/lowered speakers: contrast %.1f dB\n",
                ok ? "OK" : "FAIL", same, lag(p_even), lag(p_original), lag(p_wide), ild(h_wide), ild(h_even),
                farther - nearer, shift, wait, louder, expected, contrast);
    return ok;
}

// Renders x block by block and calls script(engine, frame) before each block, so that a test can change the room,
// the mode or the sound while it plays. A render during which the watchdog fired is repeated (see run_engine).
template <class Script>
std::vector<float> run_scripted(MaximusOutputMode mode, MaximusContentProfile profile, const std::vector<float>& x,
                                Script script) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        MaximusConfig c{};
        c.sample_rate = kFs;
        c.max_block_frames = 256;
        c.output_mode = mode;
        c.profile = profile;
        c.true_peak_limit_db = -1.0f;
        c.real_room_rt60_s = 0.35f;
        c.sensor_uncertainty = 0.08f;
        std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> e(maximus_create(&c), maximus_destroy);
        if (!e) return {};
        std::vector<float> y(x.size(), 0.0f);
        const size_t frames = x.size() / 2;
        for (size_t f = 0; f < frames; f += 256) {
            if (!script(e.get(), f)) return {};
            const uint32_t n = static_cast<uint32_t>(std::min<size_t>(256, frames - f));
            if (maximus_process_stereo_f32(e.get(), x.data() + 2 * f, y.data() + 2 * f, n) != 0) return {};
        }
        MaximusTelemetry t{};
        maximus_get_telemetry(e.get(), &t);
        if (t.watchdog_triggers == 0) return y;
    }
    return {};
}

// Loudspeakers: the nearer speaker waits for the farther one and plays quieter, so that both reach the listener
// together and balanced; the car keeps its own time alignment.
bool check_room_alignment() {
    std::vector<float> pulse(2 * 9600, 0.0f), hum(2 * kFs, 0.0f);
    pulse[2 * 4800] = pulse[2 * 4800 + 1] = 0.2f;
    for (size_t n = 0; n < kFs; ++n)
        hum[2 * n] = hum[2 * n + 1] =
            static_cast<float>(0.1 * std::sin(2.0 * kPi * 500.0 * static_cast<double>(n) / kFs));
    const auto mine = room_sound(MAXIMUS_AMBIENCE_MY_ROOM, 0), original = room_sound(MAXIMUS_AMBIENCE_LIVING_ROOM, 0);
    const auto even = uniform_room(12.0f, 12.0f, 3.0f, 0.3f, 2.0f, 30.0f);
    const auto skew = slid(even, 1, 0.6f);
    const auto speakers = [&](const std::vector<float>& x, const MaximusSoundSettings& sound, const MaximusRoom* room,
                              MaximusOutputMode mode = MAXIMUS_OUTPUT_SPEAKERS) {
        return render_room(mode, MAXIMUS_PROFILE_FIDELITY, x, sound, room);
    };
    const auto p_even = speakers(pulse, mine, &even), p_skew = speakers(pulse, mine, &skew);
    const auto h_even = speakers(hum, mine, &even), h_skew = speakers(hum, mine, &skew);
    const auto p_original = speakers(pulse, original, &skew);
    const auto c_even = speakers(hum, mine, &even, MAXIMUS_OUTPUT_CAR), c_skew = speakers(hum, mine, &skew, MAXIMUS_OUTPUT_CAR);
    if (p_even.empty() || p_skew.empty() || h_even.empty() || h_skew.empty() || p_original.empty() || c_even.empty())
        return false;
    const auto gap = [](const std::vector<float>& y) {
        return static_cast<double>(peak_frame(y, 1, 4800, 5800)) - static_cast<double>(peak_frame(y, 0, 4800, 5800));
    };
    const auto level = [](const std::vector<float>& y) {
        return db(tone(y, 0, 1, 24000, 19200, 500) / tone(y, 1, 0, 24000, 19200, 500));
    };
    const double farther = maximus_room::SpeakerDistance(skew, 0), nearer = maximus_room::SpeakerDistance(skew, 1);
    const double wait = (farther - nearer) / 343.0 * kFs, quieter = 20.0 * std::log10(nearer / farther);
    const bool aligned = gap(p_even) == 0.0 && std::abs(level(h_even)) < 0.05 && std::abs(gap(p_skew) - wait) <= 2.0 &&
                         std::abs(level(h_skew) - quieter) < 0.5;
    const bool untouched = gap(p_original) == 0.0 && c_skew == c_even;
    const bool ok = aligned && untouched;
    std::printf("[%s My room loudspeakers] right speaker %.2f m closer: it waits %.1f samples (expected %.1f) and plays "
                "%+.1f dB (expected %+.1f dB); equal distances: %+.0f samples, %+.2f dB; other ambience: %+.0f samples; "
                "car identical=%d\n",
                ok ? "OK" : "FAIL", farther - nearer, gap(p_skew), wait, level(h_skew), quieter, gap(p_even),
                level(h_even), gap(p_original), c_skew == c_even);
    return ok;
}

// Transaural: speakers that are already wide apart need less widening than close ones, and it does not come back for
// speakers that are wider still; speakers at the +/-13 deg of the laptop reference give the original setting.
bool check_room_span() {
    const auto input = transaural_input();
    const auto mine = room_sound(MAXIMUS_AMBIENCE_MY_ROOM, 0);
    const float half[5] = {10.0f, 13.0f, 20.0f, 30.0f, 45.0f};
    double gap[5];
    for (int i = 0; i < 5; ++i) {
        const auto room = uniform_room(12.0f, 12.0f, 3.0f, 0.3f, 2.0f, half[i]);
        const auto y = render_room(MAXIMUS_OUTPUT_TRANSAURAL, MAXIMUS_PROFILE_IMMERSION, input, mine, &room);
        if (y.empty()) return false;
        gap[i] = transaural_side_gap(y);
    }
    const auto laptop = render_room(MAXIMUS_OUTPUT_TRANSAURAL, MAXIMUS_PROFILE_IMMERSION, input,
                                    room_sound(MAXIMUS_AMBIENCE_LIVING_ROOM, 0), nullptr);
    if (laptop.empty()) return false;
    const double reference = transaural_side_gap(laptop);
    const bool ok = gap[0] > gap[1] && gap[1] > gap[2] && gap[2] > gap[3] && gap[3] + 0.05 >= gap[4] &&
                    gap[0] > gap[4] + 1.5 && std::abs(gap[1] - reference) < 0.3;
    std::printf("[%s My room transaural] side/mid for speakers at +/-10, 13, 20, 30, 45 deg: %+.1f, %+.1f, %+.1f, %+.1f, "
                "%+.1f dB (laptop reference %+.1f dB)\n",
                ok ? "OK" : "FAIL", gap[0], gap[1], gap[2], gap[3], gap[4], reference);
    return ok;
}

// A room that is set but not selected changes nothing, the default room is the room of the user until the host sets
// another one, and leaving My room brings every speaker value back to the original one.
bool check_room_isolation() {
    const auto x = golden_input(2);
    const auto strange = slid(uniform_room(20.0f, 25.0f, 8.0f, 0.04f, 3.5f, 55.0f), 0, 0.5f);
    int different = 0, total = 0;
    for (int m = 0; m < MAXIMUS_OUTPUT_COUNT; ++m) {
        for (const int ambience : {0, 2, 4, 10}) {
            const auto sound = room_sound(ambience, 100);
            const auto mode = static_cast<MaximusOutputMode>(m);
            const auto plain = render_room(mode, MAXIMUS_PROFILE_IMMERSION, x, sound, nullptr);
            const auto held = render_room(mode, MAXIMUS_PROFILE_IMMERSION, x, sound, &strange);
            ++total;
            if (plain.empty() || plain != held) ++different;
        }
    }

    const auto mine = room_sound(MAXIMUS_AMBIENCE_MY_ROOM, 100);
    const MaximusRoom living = maximus_room::Default();
    const auto implicit_room = render_room(MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_PROFILE_IMMERSION, x, mine, nullptr);
    const auto explicit_room = render_room(MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_PROFILE_IMMERSION, x, mine, &living);
    const bool defaulted = !implicit_room.empty() && implicit_room == explicit_room;

    const auto skew = slid(uniform_room(12.0f, 12.0f, 3.0f, 0.3f, 2.0f, 30.0f), 1, 0.6f);
    std::vector<float> noise(2 * 6 * kFs);
    uint32_t seed = 777u;
    for (float& v : noise) {
        seed = seed * 1664525u + 1013904223u;
        v = 0.2f * (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f);
    }
    double worst = 0.0;
    for (const MaximusOutputMode mode : {MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_OUTPUT_TRANSAURAL}) {
        // One second of My room, then the original ambience: from the fourth second on the render must be the one of
        // an engine that never left the original ambience, apart from the loudness matching still settling.
        const auto render = [&](bool visit) {
            auto sound = room_sound(MAXIMUS_AMBIENCE_LIVING_ROOM, 0);
            return run_scripted(mode, MAXIMUS_PROFILE_IMMERSION, noise, [&](MaximusEngine* e, size_t frame) {
                if (frame == 0) {
                    sound.ambience = visit ? MAXIMUS_AMBIENCE_MY_ROOM : MAXIMUS_AMBIENCE_LIVING_ROOM;
                    return maximus_set_sound_settings(e, &sound) == 0 && (!visit || maximus_set_room(e, &skew) == 0);
                }
                if (visit && frame >= kFs && sound.ambience == MAXIMUS_AMBIENCE_MY_ROOM) {
                    sound.ambience = MAXIMUS_AMBIENCE_LIVING_ROOM;
                    return maximus_set_sound_settings(e, &sound) == 0;
                }
                return true;
            });
        };
        worst = std::max(worst, residual_without_gain(render(true), render(false), 4 * kFs));
    }
    const bool ok = different == 0 && defaulted && worst < 1e-3;
    std::printf("[%s My room isolation] %d of %d renders of the other ambiences differ when a room is set; "
                "default room equals the built-in one=%d; after leaving My room the output is back to the original "
                "within %.1e of the peak, loudness matching aside\n",
                ok ? "OK" : "FAIL", different, total, defaulted, worst);
    return ok;
}

// The user drags the speakers and changes the size of the room while it plays: the tone that plays stays a clean tone.
// Whatever its level and phase, a tone obeys y[n+1] - 2 cos(w) y[n] + y[n-1] = 0. The slow changes of level and delay
// of a moving room barely disturb that relation, a click does. The deviation is measured against the level of the tone
// around each sample, after the first second.
bool check_room_motion() {
    constexpr double w = 2.0 * kPi * 440.0 / kFs;
    const double cw = std::cos(w), sw = std::sin(w);
    std::vector<float> tone440(2 * 4 * kFs);
    for (size_t n = 0; n < 4 * kFs; ++n)
        tone440[2 * n] = tone440[2 * n + 1] = static_cast<float>(0.2 * std::sin(w * static_cast<double>(n)));
    const MaximusRoom rooms[4] = {uniform_room(3.0f, 3.2f, 2.5f, 0.55f, 0.9f, 30.0f),
                                  uniform_room(12.0f, 18.0f, 6.0f, 0.05f, 4.0f, 30.0f),
                                  slid(uniform_room(12.0f, 12.0f, 3.0f, 0.3f, 2.0f, 30.0f), 1, 0.5f),
                                  uniform_room(12.0f, 12.0f, 3.0f, 0.3f, 2.0f, 60.0f)};
    const auto mine = room_sound(MAXIMUS_AMBIENCE_MY_ROOM, 100);
    const auto roughness = [&](const std::vector<float>& y) {
        double worst = 0.0, loudest = 0.0;
        for (size_t c = 0; c < 2; ++c) {
            for (size_t n = kFs; n + 1 < y.size() / 2; ++n) {
                const double before = y[2 * (n - 1) + c], now = y[2 * n + c], after = y[2 * (n + 1) + c];
                const double quadrature = (now * cw - after) / sw;
                const double level = std::sqrt(now * now + quadrature * quadrature);
                loudest = std::max(loudest, level);
                if (level > 1e-3) worst = std::max(worst, std::abs(after - 2.0 * cw * now + before) / level);
            }
        }
        return loudest > 0.1 ? worst : HUGE_VAL;
    };
    double moving[3] = {}, still = 0.0;
    std::vector<float> clicked;
    int i = 0;
    for (const MaximusOutputMode mode : {MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_OUTPUT_SPEAKERS, MAXIMUS_OUTPUT_TRANSAURAL}) {
        for (const MaximusRoom& room : rooms) {
            const auto y = run_scripted(mode, MAXIMUS_PROFILE_FIDELITY, tone440, [&](MaximusEngine* e, size_t frame) {
                return frame != 0 || (maximus_set_sound_settings(e, &mine) == 0 && maximus_set_room(e, &room) == 0);
            });
            if (y.empty()) return false;
            still = std::max(still, roughness(y));
            if (clicked.empty()) clicked = y;
        }
        // A new room every 0.5 s, back and forth between very different ones.
        const auto y = run_scripted(mode, MAXIMUS_PROFILE_FIDELITY, tone440, [&](MaximusEngine* e, size_t frame) {
            if (frame == 0 && maximus_set_sound_settings(e, &mine) != 0) return false;
            return frame % 24576 != 0 || maximus_set_room(e, &rooms[(frame / 24576) % 4]) == 0;
        });
        if (y.empty()) return false;
        moving[i++] = roughness(y);
    }
    // The measure must see a click: a 1 dB drop of the level at the crest of the tone.
    const size_t crest = peak_frame(clicked, 0, 2 * kFs, 2 * kFs + 120);
    for (size_t n = crest; n < clicked.size() / 2; ++n) {
        clicked[2 * n] *= 0.89f;
        clicked[2 * n + 1] *= 0.89f;
    }
    const double click = roughness(clicked);
    const double worst = std::max({moving[0], moving[1], moving[2]});
    const bool ok = still < 1e-3 && worst < 0.05 && click > 0.08;
    std::printf("[%s My room motion] deviation from a pure tone while the room changes every 0.5 s (headphones, "
                "speakers, transaural): %.2f%%, %.2f%%, %.2f%% of its level; in still rooms %.4f%%; a 1 dB click: "
                "%.1f%%\n",
                ok ? "OK" : "FAIL", 100.0 * moving[0], 100.0 * moving[1], 100.0 * moving[2], 100.0 * still,
                100.0 * click);
    return ok;
}

// Random rooms, modes and ambiences switched while noise plays: always finite and never clipping.
bool check_room_fuzz() {
    uint32_t seed = 20240611u;
    const auto random = [&seed] {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<float>(seed >> 8) / 16777216.0f;
    };
    const auto between = [&random](float low, float high) { return low + (high - low) * random(); };
    MaximusConfig c{};
    c.sample_rate = kFs;
    c.max_block_frames = 256;
    c.output_mode = MAXIMUS_OUTPUT_BINAURAL;
    c.profile = MAXIMUS_PROFILE_IMMERSION;
    c.true_peak_limit_db = -1.0f;
    c.real_room_rt60_s = 0.35f;
    c.sensor_uncertainty = 0.08f;
    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> e(maximus_create(&c), maximus_destroy);
    if (!e) return false;
    std::vector<float> in(2 * 256), out(2 * 256);
    bool finite = true, accepted = true, processed = true;
    float peak = 0.0f;
    for (int block = 0; block < 4000; ++block) {
        if (block % 4 == 0) {
            MaximusRoom room{};
            room.width_m = between(1.0f, 40.0f);
            room.depth_m = between(1.0f, 40.0f);
            room.height_m = between(1.0f, 15.0f);
            for (float& a : room.absorption) a = between(0.0f, 1.0f);
            for (float& v : room.listener_m) v = between(-1.0f, 40.0f);
            for (auto& speaker : room.speaker_m)
                for (float& v : speaker) v = between(-1.0f, 40.0f);
            room.listener_yaw_deg = between(-400.0f, 400.0f);
            maximus_room::Sanitize(room);
            accepted = accepted && maximus_room::Valid(room) && maximus_set_room(e.get(), &room) == 0;
        }
        if (block % 25 == 0) {
            const int ambience = random() < 0.7f ? static_cast<int>(MAXIMUS_AMBIENCE_MY_ROOM)
                                                 : static_cast<int>(random() * static_cast<float>(MAXIMUS_AMBIENCE_COUNT));
            const auto sound = room_sound(ambience, 20 + static_cast<int>(random() * 160.0f));
            maximus_set_mode(e.get(),
                             static_cast<MaximusOutputMode>(static_cast<int>(random() * static_cast<float>(MAXIMUS_OUTPUT_COUNT))),
                             MAXIMUS_PROFILE_IMMERSION);
            accepted = accepted && maximus_set_sound_settings(e.get(), &sound) == 0;
        }
        for (float& v : in) v = 0.5f * (2.0f * random() - 1.0f);
        processed = processed && maximus_process_stereo_f32(e.get(), in.data(), out.data(), 256) == 0;
        for (float v : out) {
            finite = finite && std::isfinite(v);
            peak = std::max(peak, std::abs(v));
        }
    }
    const bool ok = finite && accepted && processed && peak <= 1.0f;
    std::printf("[%s My room stress] 4000 blocks with a new random room every 4 blocks and a new mode and ambience every "
                "25: finite=%d, rooms accepted=%d, processed=%d, peak=%.4f\n",
                ok ? "OK" : "FAIL", finite, accepted, processed, peak);
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------------
// Parametric EQ section: the AutoEQ style filter list (up to a fixed count of biquads plus a preamp) applied by the
// speaker path of the engine, checked against the cookbook formulas and against the curve the studio draws.
// ---------------------------------------------------------------------------------------------------------------------

// Builds one filter record; Q and gain are converted to the hundredths and tenths of a dB units of the API.
MaximusPeqFilter peq_filter(MaximusPeqType type, uint32_t hz, double q, double gain_db) {
    MaximusPeqFilter f{};
    f.type = static_cast<uint16_t>(type);
    f.hz = hz;
    f.q_hundredths = static_cast<uint16_t>(std::lround(q * 100.0));
    f.gain_tenths = static_cast<int16_t>(std::lround(gain_db * 10.0));
    return f;
}

// An enabled parametric EQ record with the given preamp (tenths of a dB) and filters.
MaximusParametricEq peq_record(int preamp_tenths, std::initializer_list<MaximusPeqFilter> filters) {
    MaximusParametricEq eq{};
    eq.enabled = 1;
    eq.preamp_tenths = preamp_tenths;
    for (const auto& f : filters) eq.filter[eq.count++] = f;
    return eq;
}

using EnginePtr = std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)>;

// Engine on the speaker path with the Fidelity profile, so that the only coloration is the one under test.
EnginePtr peq_engine() {
    MaximusConfig c{};
    c.sample_rate = kFs;
    c.max_block_frames = 256;
    c.output_mode = MAXIMUS_OUTPUT_SPEAKERS;
    c.profile = MAXIMUS_PROFILE_FIDELITY;
    c.true_peak_limit_db = -1.0f;
    c.real_room_rt60_s = 0.35f;
    c.sensor_uncertainty = 0.08f;
    return EnginePtr(maximus_create(&c), maximus_destroy);
}

// Processes the frames from to (exclusive) of x into y in blocks of 256; false on an engine error.
bool peq_render(MaximusEngine* e, const std::vector<float>& x, std::vector<float>& y, size_t from, size_t to) {
    for (size_t f = from; f < to; f += 256) {
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(256, to - f));
        if (maximus_process_stereo_f32(e, x.data() + 2 * f, y.data() + 2 * f, n) != 0) return false;
    }
    return true;
}

// Stereo render through the speaker path: `first` is set before the first block and `next` at frame `switchAt`.
// The watchdog compares the duration of a block with its real time, so a render during which it fired is repeated,
// unless the caller asks for the count (one attempt, the signal itself may be what triggers the engine safety net).
std::vector<float> run_peq(const std::vector<float>& x, const MaximusParametricEq* first,
                           const MaximusParametricEq* next = nullptr, size_t switchAt = 0,
                           uint32_t* watchdog = nullptr) {
    const size_t frames = x.size() / 2;
    for (int attempt = 0; attempt < 20; ++attempt) {
        auto e = peq_engine();
        if (!e || (first && maximus_set_parametric_eq(e.get(), first) != 0)) return {};
        std::vector<float> y(x.size(), 0.0f);
        if (!next) {
            if (!peq_render(e.get(), x, y, 0, frames)) return {};
        } else if (!peq_render(e.get(), x, y, 0, switchAt) || maximus_set_parametric_eq(e.get(), next) != 0 ||
                   !peq_render(e.get(), x, y, switchAt, frames)) {
            return {};
        }
        MaximusTelemetry t{};
        maximus_get_telemetry(e.get(), &t);
        if (watchdog) *watchdog = t.watchdog_triggers;
        if (watchdog || t.watchdog_triggers == 0) return y;
    }
    return {};
}

// Stereo sum of sines (identical on both channels), one per frequency, each with the given amplitude.
std::vector<float> tones_input(std::initializer_list<double> freqs, double amplitude, size_t frames) {
    std::vector<float> x(frames * 2);
    for (size_t n = 0; n < frames; ++n) {
        double v = 0;
        for (double hz : freqs) v += amplitude * std::sin(2 * kPi * hz * static_cast<double>(n) / kFs);
        x[2*n] = x[2*n+1] = static_cast<float>(v);
    }
    return x;
}

// Measures the gain of the EQ tone by tone: ten sines are rendered with and without a record and each level ratio is
// compared with what the biquad formulas give (peak, shelves, high and low pass, preamp; tolerances 0.05 to 4 dB,
// wider where the response is steep). Six filters plus the preamp must then match the response drawn by the studio
// within 0.15 dB, so that what the user sees is what the engine plays.
bool check_peq_response() {
    constexpr size_t frames = 49152;
    const std::initializer_list<double> freqs = {40, 100, 250, 500, 1000, 2000, 4000, 8000, 12000, 16000};
    const auto x = tones_input(freqs, 0.02, frames);
    const auto base = run_peq(x, nullptr);
    if (base.empty()) return false;
    const auto response = [&](const std::vector<float>& y, double hz) {
        return db(tone(y, 1, 0, 12000, 9600, hz) / tone(base, 1, 0, 12000, 9600, hz));
    };

    // Properties of each filter type that follow from the cookbook, independent of the shared design code.
    struct Probe { double hz, expected, tolerance; };
    struct Case { const char* name; MaximusParametricEq eq; std::vector<Probe> probes; };
    const Case cases[] = {
        {"peak +9 dB Q2 at 1 kHz", peq_record(0, {peq_filter(MAXIMUS_PEQ_PEAK, 1000, 2.0, 9.0)}),
         {{1000, 9.0, 0.1}, {40, 0.0, 0.1}, {16000, 0.0, 0.1}}},
        {"low shelf +6 dB at 250 Hz", peq_record(0, {peq_filter(MAXIMUS_PEQ_LOW_SHELF, 250, 0.71, 6.0)}),
         {{250, 3.0, 0.1}, {40, 6.0, 0.4}, {4000, 0.0, 0.3}}},
        {"high shelf -5 dB at 4 kHz", peq_record(0, {peq_filter(MAXIMUS_PEQ_HIGH_SHELF, 4000, 0.71, -5.0)}),
         {{4000, -2.5, 0.1}, {250, 0.0, 0.2}, {16000, -5.0, 0.6}}},
        {"high-pass 1 kHz", peq_record(0, {peq_filter(MAXIMUS_PEQ_HIGH_PASS, 1000, 0.7071, 0.0)}),
         {{1000, -3.01, 0.1}, {100, -40.0, 1.5}, {16000, 0.0, 0.5}}},
        {"low-pass 2 kHz", peq_record(0, {peq_filter(MAXIMUS_PEQ_LOW_PASS, 2000, 0.7071, 0.0)}),
         {{2000, -3.01, 0.1}, {40, 0.0, 0.1}, {4000, -12.3, 1.5}, {16000, -45.0, 4.0}}},
        {"preamp -6 dB", peq_record(-60, {}), {{1000, -6.0, 0.05}, {40, -6.0, 0.05}, {16000, -6.0, 0.05}}},
        {"preamp +6 dB", peq_record(60, {}), {{1000, 6.0, 0.05}, {16000, 6.0, 0.05}}},
    };
    bool ok = true;
    for (const auto& c : cases) {
        const auto y = run_peq(x, &c.eq);
        if (y.empty()) return false;
        bool good = true;
        std::string detail;
        for (const auto& p : c.probes) {
            const double got = response(y, p.hz);
            good = good && std::abs(got - p.expected) <= p.tolerance;
            char buf[64];
            std::snprintf(buf, sizeof(buf), " %g Hz=%+.2f(%+.1f)", p.hz, got, p.expected);
            detail += buf;
        }
        std::printf("[%s PEQ %s]%s dB\n", good ? "OK" : "FAIL", c.name, detail.c_str());
        ok = ok && good;
    }

    // Several filters and the preamp together, against the response the studio draws.
    const auto eq = peq_record(-60, {peq_filter(MAXIMUS_PEQ_HIGH_PASS, 30, 0.7071, 0.0),
                                     peq_filter(MAXIMUS_PEQ_LOW_SHELF, 120, 0.71, 6.0),
                                     peq_filter(MAXIMUS_PEQ_PEAK, 250, 4.0, -8.0),
                                     peq_filter(MAXIMUS_PEQ_PEAK, 1000, 2.0, 9.0),
                                     peq_filter(MAXIMUS_PEQ_HIGH_SHELF, 8000, 0.71, -5.0),
                                     peq_filter(MAXIMUS_PEQ_LOW_PASS, 14000, 0.7071, 0.0)});
    const auto y = run_peq(x, &eq);
    if (y.empty()) return false;
    double worst = 0.0;
    for (double hz : freqs) worst = std::max(worst, std::abs(response(y, hz) - maximus_peq::response_db(eq, hz, kFs)));
    const bool curve = worst < 0.15;
    std::printf("[%s PEQ curve] 6 filters + preamp: largest gap between the engine and the drawn response %.3f dB\n",
                curve ? "OK" : "FAIL", worst);
    return ok && curve;
}

// A disabled, empty or all-zero-gain record must leave the signal bit-exact (the EQ is a true bypass), a boost must be
// audible, and switching back to an empty record must restore the bit-exact original once the crossfade is over.
// The switch itself is a 10 ms crossfade: no click (largest step within 1.25 times the natural slope of the sine) and
// the old state is followed for the first samples.
bool check_peq_bypass_and_transition() {
    constexpr size_t frames = 49152, at = 24576;
    const auto steady_tones = tones_input({50, 1000, 2000, 2780, 10000}, 0.025, frames);
    const auto base = run_peq(steady_tones, nullptr);
    if (base.empty()) return false;

    auto disabled = peq_record(-60, {peq_filter(MAXIMUS_PEQ_PEAK, 1000, 1.0, 9.0)});
    disabled.enabled = 0;
    const auto empty = peq_record(0, {});
    const auto neutral = peq_record(0, {peq_filter(MAXIMUS_PEQ_PEAK, 1000, 1.0, 0.0),
                                        peq_filter(MAXIMUS_PEQ_HIGH_SHELF, 8000, 0.71, 0.0)});
    const auto boost = peq_record(0, {peq_filter(MAXIMUS_PEQ_PEAK, 1000, 1.0, 9.0)});
    const bool exact = run_peq(steady_tones, &disabled) == base && run_peq(steady_tones, &empty) == base &&
                       run_peq(steady_tones, &neutral) == base;
    const auto released = run_peq(steady_tones, &boost, &empty, at);
    const bool audible = !released.empty() && !std::equal(released.begin() + 2 * 20000, released.begin() + 2 * at,
                                                          base.begin() + 2 * 20000);
    const bool restored = !released.empty() && std::equal(released.begin() + 2 * 36000, released.end(), base.begin() + 2 * 36000);
    std::printf("[%s PEQ bypass] disabled, empty and neutral records are bit-exact=%d; boost audible=%d; bit-exact again "
                "after switching off=%d\n", exact && audible && restored ? "OK" : "FAIL", exact, audible, restored);

    // A switch crossfades over 10 ms: the first samples still follow the old state, no click, then the new steady state.
    const auto sine = tones_input({1100}, 0.1, frames);
    const auto sine_base = run_peq(sine, nullptr);
    const auto none = peq_record(0, {});
    const auto loud = peq_record(0, {peq_filter(MAXIMUS_PEQ_PEAK, 1100, 1.0, 12.0)});
    const auto sine_loud = run_peq(sine, &loud);
    const auto on = run_peq(sine, nullptr, &loud, at);
    const auto off = run_peq(sine, &loud, &none, at);
    if (sine_base.empty() || sine_loud.empty() || on.empty() || off.empty()) return false;
    const auto gap = [](const std::vector<float>& a, const std::vector<float>& b, size_t from, size_t to) {
        double worst = 0.0;
        for (size_t i = from; i < to; ++i) worst = std::max(worst, static_cast<double>(std::abs(a[2*i] - b[2*i])));
        return worst;
    };
    const auto slope = [](const std::vector<float>& y, size_t from, size_t to) {
        double worst = 0.0;
        for (size_t i = from; i < to; ++i) worst = std::max(worst, static_cast<double>(std::abs(y[2*i] - y[2*i-2])));
        return worst;
    };
    const double span = gap(sine_loud, sine_base, 40000, 41000);
    const double limit = 1.25 * std::max(slope(sine_loud, 40000, 41000), slope(sine_base, 40000, 41000));
    // The limiter looks ahead, so a change made at frame `at` reaches the output `latency` frames later.
    const size_t seen = at + maximus_get_latency_frames(peq_engine().get());
    const double start_on = gap(on, sine_base, seen, seen + 4) / span, start_off = gap(off, sine_loud, seen, seen + 4) / span;
    const double end_on = gap(on, sine_loud, seen + 1440, frames), end_off = gap(off, sine_base, seen + 1440, frames);
    const double step = std::max(slope(on, seen - 2, seen + 1000), slope(off, seen - 2, seen + 1000));
    const bool smooth = start_on < 0.02 && start_off < 0.02 && end_on < 0.001 && end_off < 0.001 && step <= limit;
    std::printf("[%s PEQ transition] first 4 samples vs the old state (%.4f, %.4f of the difference); settled after 30 ms "
                "(%.5f, %.5f); largest step %.4f (limit %.4f)\n",
                smooth ? "OK" : "FAIL", start_on, start_off, end_on, end_off, step, limit);
    return exact && audible && restored && smooth;
}

// The EQ on mono, 2 channel (center and LFE), 5.1 and 7.1 inputs: every channel gets the drawn response (within
// 0.15 dB), enabling it mid-stream converges to the same output as having it from the start (difference under 2e-4)
// and disabling it again returns the bit-exact original.
bool check_peq_multichannel() {
    struct Layout { const char* name; uint32_t channels, mask; };
    const Layout layouts[] = {{"mono", 1, 0x4}, {"FC+LFE", 2, 0xC}, {"5.1", 6, 0x3F}, {"7.1", 8, 0x63F}};
    const auto eq = peq_record(-30, {peq_filter(MAXIMUS_PEQ_PEAK, 600, 1.0, 12.0),
                                     peq_filter(MAXIMUS_PEQ_HIGH_SHELF, 1000, 0.71, -6.0)});
    constexpr size_t frames = kFs / 2, at = 5120;
    bool ok = true;
    for (const auto& layout : layouts) {
        const uint32_t ch = layout.channels;
        MaximusConfig c{};
        c.sample_rate = kFs;
        c.max_block_frames = 256;
        c.output_mode = MAXIMUS_OUTPUT_BINAURAL;
        c.profile = MAXIMUS_PROFILE_GOD;
        c.true_peak_limit_db = -1.0f;
        c.real_room_rt60_s = 0.35f;
        c.sensor_uncertainty = 0.08f;
        c.channels = ch;
        c.channel_mask = layout.mask;
        const auto render = [&](const std::vector<float>& x, const MaximusParametricEq* first,
                                const MaximusParametricEq* next) -> std::vector<float> {
            EnginePtr e(maximus_create(&c), maximus_destroy);
            if (!e || (first && maximus_set_parametric_eq(e.get(), first) != 0)) return {};
            std::vector<float> y(x.size(), 0.0f);
            for (size_t f = 0; f < frames; f += 256) {
                if (next && f == at && maximus_set_parametric_eq(e.get(), next) != 0) return {};
                const uint32_t n = static_cast<uint32_t>(std::min<size_t>(256, frames - f));
                if (maximus_process_f32(e.get(), x.data() + f * ch, y.data() + f * ch, n) != 0) return {};
            }
            return y;
        };
        const auto amplitude = [&](const std::vector<float>& y, uint32_t k, double hz) {
            double re = 0.0, im = 0.0;
            for (size_t i = 4800; i < frames; ++i) {
                const double ph = 2.0 * kPi * hz * static_cast<double>(i) / kFs;
                re += y[i * ch + k] * std::cos(ph);
                im -= y[i * ch + k] * std::sin(ph);
            }
            return 2.0 * std::sqrt(re * re + im * im) / static_cast<double>(frames - 4800);
        };
        std::vector<float> x(frames * ch);
        for (size_t i = 0; i < frames; ++i)
            for (uint32_t k = 0; k < ch; ++k)
                x[i * ch + k] = static_cast<float>(0.05 * std::sin(2.0 * kPi * (300.0 + 150.0 * k) * i / kFs));
        const auto none = peq_record(0, {});
        const auto plain = render(x, nullptr, nullptr), early = render(x, &eq, nullptr), late = render(x, nullptr, &eq),
                   released = render(x, &eq, &none);
        if (plain.empty() || early.empty() || late.empty() || released.empty()) return false;
        double worst = 0.0;
        for (uint32_t k = 0; k < ch; ++k) {
            const double hz = 300.0 + 150.0 * k;
            worst = std::max(worst, std::abs(db(amplitude(early, k, hz) / amplitude(plain, k, hz)) -
                                             maximus_peq::response_db(eq, hz, kFs)));
        }
        double gap = 0.0;
        for (size_t i = (at + 2000) * ch; i < early.size(); ++i)
            gap = std::max(gap, static_cast<double>(std::abs(early[i] - late[i])));
        const bool restored = std::equal(released.begin() + (at + 2000) * ch, released.end(), plain.begin() + (at + 2000) * ch);
        const bool good = worst < 0.15 && gap < 2e-4 && restored;
        std::printf("[%s PEQ %s] gain per channel vs the drawn response: %.3f dB; enabled mid-stream vs from the start: "
                    "%.6f; bit-exact after switching off=%d\n", good ? "OK" : "FAIL", layout.name, worst, gap, restored);
        ok = ok && good;
    }
    return ok;
}

// API validation of the parametric EQ record: null pointers and sixteen kinds of out-of-range or malformed record
// (filter count, frequency 20 Hz to 20 kHz, Q 0.1 to 20, gain and preamp -24 to +12 dB, nonzero gain on a pass filter,
// unknown type, reserved fields, filters beyond the count) must be refused with -1 and must not disturb the record in
// force. Then the worst legal record (16 narrow +12 dB peaks and +12 dB preamp) on noise must stay finite and under
// the -1 dBTP limiter ceiling of 0.8913.
bool check_peq_contract() {
    const auto good = peq_record(-30, {peq_filter(MAXIMUS_PEQ_PEAK, 1000, 2.0, 9.0)});
    auto e = peq_engine();
    if (!e) return false;
    bool ok = maximus_set_parametric_eq(e.get(), &good) == 0 && maximus_set_parametric_eq(nullptr, &good) == -1 &&
              maximus_set_parametric_eq(e.get(), nullptr) == -1;
    struct Bad { const char* name; void (*edit)(MaximusParametricEq&); };
    const Bad bad[] = {
        {"count 17", [](MaximusParametricEq& q) { q.count = 17; }},
        {"count -1", [](MaximusParametricEq& q) { q.count = -1; }},
        {"hz 19", [](MaximusParametricEq& q) { q.filter[0].hz = 19; }},
        {"hz 20001", [](MaximusParametricEq& q) { q.filter[0].hz = 20001; }},
        {"Q 0.09", [](MaximusParametricEq& q) { q.filter[0].q_hundredths = 9; }},
        {"Q 20.01", [](MaximusParametricEq& q) { q.filter[0].q_hundredths = 2001; }},
        {"gain +12.1", [](MaximusParametricEq& q) { q.filter[0].gain_tenths = 121; }},
        {"gain -24.1", [](MaximusParametricEq& q) { q.filter[0].gain_tenths = -241; }},
        {"gain on a high-pass", [](MaximusParametricEq& q) { q.filter[0].type = MAXIMUS_PEQ_HIGH_PASS; }},
        {"unknown type", [](MaximusParametricEq& q) { q.filter[0].type = MAXIMUS_PEQ_TYPE_COUNT; }},
        {"enabled 2", [](MaximusParametricEq& q) { q.enabled = 2; }},
        {"reserved", [](MaximusParametricEq& q) { q.reserved = 1; }},
        {"filter reserved", [](MaximusParametricEq& q) { q.filter[0].reserved = 1; }},
        {"preamp +12.1", [](MaximusParametricEq& q) { q.preamp_tenths = 121; }},
        {"preamp -24.1", [](MaximusParametricEq& q) { q.preamp_tenths = -241; }},
        {"filter beyond count", [](MaximusParametricEq& q) { q.filter[1].hz = 1000; }},
    };
    int rejected = 0;
    for (const auto& b : bad) {
        auto q = good;
        b.edit(q);
        const bool no = maximus_set_parametric_eq(e.get(), &q) == -1;
        rejected += no;
        if (!no) std::printf("  accepted: %s\n", b.name);
    }
    // The rejected records left the accepted one in place: +9 dB - 3 dB at 1 kHz.
    constexpr size_t frames = 24000;
    const auto x = tones_input({1000}, 0.05, frames);
    std::vector<float> y(x.size(), 0.0f);
    const auto base = run_peq(x, nullptr);
    if (base.empty() || !peq_render(e.get(), x, y, 0, frames)) return false;
    const double kept = db(tone(y, 1, 0, 4800, 19200, 1000) / tone(base, 1, 0, 4800, 19200, 1000));
    const bool unchanged = std::abs(kept - 6.0) < 0.1;

    // The worst record there is, on noise at two levels: always finite and held by the limiter. The loudest case also
    // trips the engine safety net (a sample above +18 dBFS before the limiter), which is not an error.
    MaximusParametricEq extreme{};
    extreme.enabled = 1;
    extreme.preamp_tenths = 120;
    extreme.count = MAXIMUS_PEQ_MAX_FILTERS;
    for (int i = 0; i < MAXIMUS_PEQ_MAX_FILTERS; ++i) extreme.filter[i] = peq_filter(MAXIMUS_PEQ_PEAK, 100 + 150 * i, 20.0, 12.0);
    const auto worst_case = [&](float level, uint32_t& watchdog) {
        std::vector<float> noise(frames * 2);
        uint32_t seed = 987654321;
        for (auto& v : noise) {
            seed = seed * 1664525u + 1013904223u;
            v = level * (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f);
        }
        const auto out = run_peq(noise, &extreme, nullptr, 0, &watchdog);
        float peak = out.empty() ? 9.0f : 0.0f;
        for (float v : out) peak = std::max(peak, std::isfinite(v) ? std::abs(v) : 9.0f);
        return peak;
    };
    uint32_t guard_moderate = 0, guard_loud = 0;
    const float moderate = worst_case(0.2f, guard_moderate), loud = worst_case(0.9f, guard_loud);
    const bool held = moderate <= 0.8913f && loud <= 0.8913f && moderate > 0.3f && loud > 0.3f;
    const bool passed = ok && rejected == static_cast<int>(std::size(bad)) && unchanged && held;
    std::printf("[%s PEQ contract] invalid records rejected %d of %d; state kept after the rejections (%+.2f dB); "
                "worst-case record on noise: peak %.4f at 0.2 (safety net %u), %.4f at 0.9 (safety net %u)\n",
                passed ? "OK" : "FAIL", rejected, static_cast<int>(std::size(bad)), kept, moderate, guard_moderate, loud,
                guard_loud);
    return passed;
}

// Runs the four parametric EQ checks; every check runs even if an earlier one failed.
bool check_parametric_eq() {
    bool ok = check_peq_response();
    ok = check_peq_bypass_and_transition() && ok;
    ok = check_peq_multichannel() && ok;
    ok = check_peq_contract() && ok;
    return ok;
}

// ---------------------------------------------------------------------------------------------------------------------
// Output options section: balance, loudness compensation, mono, left/right swap and the final true peak ceiling,
// applied after the spatial stage.
// ---------------------------------------------------------------------------------------------------------------------

// Builds an output options record from the defaults; the ceiling is in tenths of a dBTP (default -1.0 dBTP).
MaximusOutputOptions output_record(int balance, int loudness, int mono, int swap, int ceiling_tenths = -10) {
    MaximusOutputOptions o = maximus_output::defaults;
    o.balance = balance;
    o.loudness = loudness;
    o.mono = mono;
    o.swap = swap;
    o.ceiling_tenths = ceiling_tenths;
    return o;
}

// Stereo render without the spatial stage, so that the channels reach the output options as they came in. `first` is
// set before the first block and `next` at frame `switchAt`. A render during which the watchdog fired is repeated.
std::vector<float> run_output(const std::vector<float>& x, const MaximusOutputOptions* first,
                              const MaximusOutputOptions* next = nullptr, size_t switchAt = 0) {
    const size_t frames = x.size() / 2;
    for (int attempt = 0; attempt < 20; ++attempt) {
        auto e = peq_engine();
        if (!e) return {};
        maximus_set_spatial(e.get(), 0);
        if (first && maximus_set_output_options(e.get(), first) != 0) return {};
        std::vector<float> y(x.size(), 0.0f);
        if (!next) {
            if (!peq_render(e.get(), x, y, 0, frames)) return {};
        } else if (!peq_render(e.get(), x, y, 0, switchAt) || maximus_set_output_options(e.get(), next) != 0 ||
                   !peq_render(e.get(), x, y, switchAt, frames)) {
            return {};
        }
        MaximusTelemetry t{};
        maximus_get_telemetry(e.get(), &t);
        if (t.watchdog_triggers == 0) return y;
    }
    return {};
}

// Balance, mono and swap on two sines (440 Hz left, 660 Hz right): a neutral record must be bit-exact; balance +50
// halves the left channel (-6.02 dB), balance -100 silences the right one, mono puts half of each channel in both
// outputs and swap exchanges the channels. Measured per channel and tone, every gain within 0.1 dB of the expectation.
bool check_output_channels() {
    constexpr size_t frames = kFs, from = 24000, length = 12000;
    constexpr double left_hz = 440.0, right_hz = 660.0;
    std::vector<float> x(frames * 2);
    for (size_t n = 0; n < frames; ++n) {
        x[2*n] = static_cast<float>(0.05 * std::sin(2 * kPi * left_hz * static_cast<double>(n) / kFs));
        x[2*n+1] = static_cast<float>(0.05 * std::sin(2 * kPi * right_hz * static_cast<double>(n) / kFs));
    }
    const auto base = run_output(x, nullptr);
    if (base.empty()) return false;
    const auto neutral = output_record(0, 0, 0, 0);
    const bool exact = run_output(x, &neutral) == base;

    // Gain of one channel at one tone, relative to the channel that carries that tone without options (dB; -200 when it is gone).
    const auto gain = [&](const std::vector<float>& y, int channel, double hz) {
        const double a = tone(y, channel == 0, channel == 1, from, length, hz);
        const double b = tone(base, hz == left_hz, hz == right_hz, from, length, hz);
        return a < 1e-7 ? -200.0 : db(a / b);
    };
    struct Probe { int channel; double hz, expected; };
    struct Case { const char* name; MaximusOutputOptions options; std::vector<Probe> probes; };
    const double half = -6.0206;
    const Case cases[] = {
        {"balance +50", output_record(50, 0, 0, 0), {{0, left_hz, half}, {1, right_hz, 0.0}}},
        {"balance -100", output_record(-100, 0, 0, 0), {{0, left_hz, 0.0}, {1, right_hz, -200.0}}},
        {"mono", output_record(0, 0, 1, 0),
         {{0, left_hz, half}, {0, right_hz, half}, {1, left_hz, half}, {1, right_hz, half}}},
        {"swap", output_record(0, 0, 0, 1),
         {{1, left_hz, 0.0}, {0, right_hz, 0.0}, {0, left_hz, -200.0}, {1, right_hz, -200.0}}},
    };
    bool ok = exact;
    std::printf("[%s Output] neutral options are bit-exact: %d\n", exact ? "OK" : "FAIL", exact);
    for (const auto& c : cases) {
        const auto y = run_output(x, &c.options);
        if (y.empty()) return false;
        double worst = 0.0;
        for (const auto& p : c.probes) {
            const double g = gain(y, p.channel, p.hz);
            worst = std::max(worst, p.expected <= -150.0 ? (g <= -150.0 ? 0.0 : 100.0) : std::abs(g - p.expected));
        }
        const bool good = worst < 0.1;
        std::printf("[%s Output %s] worst deviation from the expected channel gains: %.3f dB\n", good ? "OK" : "FAIL",
                    c.name, worst);
        ok = ok && good;
    }
    return ok;
}

// Loudness compensation at 100 percent must follow the two shelves of the shared design (bass and treble boost, within
// 0.1 dB) while leaving the middle alone (under 0.6 dB, bass over 4.5 dB, treble over 2 dB), and returning to 0 must give
// back the bit-exact signal.
bool check_output_loudness() {
    constexpr size_t frames = 49152;
    const auto x = tones_input({50, 1000, 16000}, 0.02, frames);
    const auto base = run_output(x, nullptr);
    const auto full = output_record(0, 100, 0, 0), none = output_record(0, 0, 0, 0);
    const auto loud = run_output(x, &full);
    if (base.empty() || loud.empty()) return false;
    const auto gain = [&](const std::vector<float>& y, double hz) {
        return db(tone(y, 1, 0, 12000, 9600, hz) / tone(base, 1, 0, 12000, 9600, hz));
    };
    // The drawn response: the two shelves of the shared design.
    const auto expected = [](double hz) {
        return maximus_peq::magnitude_db(maximus_peq::design(MAXIMUS_PEQ_LOW_SHELF, maximus_output::kLoudnessBassHz, 0.7071,
                                                             maximus_output::loudness_bass_db(100), kFs), hz, kFs) +
               maximus_peq::magnitude_db(maximus_peq::design(MAXIMUS_PEQ_HIGH_SHELF, maximus_output::kLoudnessTrebleHz,
                                                             0.7071, maximus_output::loudness_treble_db(100), kFs), hz, kFs);
    };
    double worst = 0.0;
    for (const double hz : {50.0, 1000.0, 16000.0}) worst = std::max(worst, std::abs(gain(loud, hz) - expected(hz)));
    const double bass = gain(loud, 50), middle = gain(loud, 1000), treble = gain(loud, 16000);
    // Back to zero (at frame 20000) is exact again.
    const auto released = run_output(x, &full, &none, 20000);
    const bool restored = !released.empty() && std::equal(released.begin() + 2 * 30000, released.end(), base.begin() + 2 * 30000);
    const bool good = worst < 0.1 && bass > 4.5 && std::abs(middle) < 0.6 && treble > 2.0 && restored;
    std::printf("[%s Output loudness] 50 Hz %+.2f dB, 1 kHz %+.2f dB, 16 kHz %+.2f dB; deviation from the shelves %.3f dB; "
                "exact after returning to 0=%d\n", good ? "OK" : "FAIL", bass, middle, treble, worst, restored);
    return good;
}

// The configurable true peak ceiling (-12, -6 and -1 dBTP) on a 0.99 sine: the output never exceeds the ceiling
// (1e-6 slack) and is not squashed far below it (peak above 90 percent of the ceiling).
bool check_output_ceiling() {
    constexpr size_t frames = kFs;
    const auto x = tones_input({1000}, 0.99, frames);
    bool ok = true;
    for (const int tenths : {-120, -60, -10}) {
        const auto options = output_record(0, 0, 0, 0, tenths);
        const auto y = run_output(x, &options);
        if (y.empty()) return false;
        const double ceiling = std::pow(10.0, tenths / 200.0);
        double peak = 0.0;
        for (const float v : y) peak = std::max(peak, static_cast<double>(std::abs(v)));
        const bool good = peak <= ceiling + 1e-6 && peak > 0.9 * ceiling;
        std::printf("[%s Output ceiling %.1f dBTP] peak %.4f for a ceiling of %.4f\n", good ? "OK" : "FAIL", tenths / 10.0,
                    peak, ceiling);
        ok = ok && good;
    }
    return ok;
}

// Swap and mono on 2 channel (center and LFE), 5.1 and 7.1 streams: they only act on the left/right pairs, center and
// LFE pass untouched. Each output channel is analysed against every input tone, gain error under 0.02 (linear).
bool check_output_multichannel() {
    struct Layout { const char* name; uint32_t channels, mask; std::vector<uint32_t> partner; };
    // partner[k]: the channel k is paired with as left/right (itself when it has none: center, LFE).
    const Layout layouts[] = {{"FC+LFE", 2, 0xC, {0, 1}},
                              {"5.1", 6, 0x3F, {1, 0, 2, 3, 5, 4}},
                              {"7.1", 8, 0x63F, {1, 0, 2, 3, 5, 4, 7, 6}}};
    constexpr size_t frames = kFs, from = 24000;
    bool ok = true;
    for (const auto& layout : layouts) {
        const uint32_t ch = layout.channels;
        MaximusConfig c{};
        c.sample_rate = kFs;
        c.max_block_frames = 256;
        c.output_mode = MAXIMUS_OUTPUT_BINAURAL;
        c.profile = MAXIMUS_PROFILE_GOD;
        c.true_peak_limit_db = -1.0f;
        c.real_room_rt60_s = 0.35f;
        c.sensor_uncertainty = 0.08f;
        c.channels = ch;
        c.channel_mask = layout.mask;
        const auto render = [&](const std::vector<float>& x, const MaximusOutputOptions* options) -> std::vector<float> {
            EnginePtr e(maximus_create(&c), maximus_destroy);
            if (!e || (options && maximus_set_output_options(e.get(), options) != 0)) return {};
            std::vector<float> y(x.size(), 0.0f);
            for (size_t f = 0; f < frames; f += 256) {
                const uint32_t n = static_cast<uint32_t>(std::min<size_t>(256, frames - f));
                if (maximus_process_f32(e.get(), x.data() + f * ch, y.data() + f * ch, n) != 0) return {};
            }
            return y;
        };
        const auto amplitude = [&](const std::vector<float>& y, uint32_t k, double hz) {
            double re = 0.0, im = 0.0;
            for (size_t i = from; i < frames; ++i) {
                const double ph = 2.0 * kPi * hz * static_cast<double>(i) / kFs;
                re += y[i * ch + k] * std::cos(ph);
                im -= y[i * ch + k] * std::sin(ph);
            }
            return 2.0 * std::sqrt(re * re + im * im) / static_cast<double>(frames - from);
        };
        std::vector<float> x(frames * ch);
        for (size_t i = 0; i < frames; ++i)
            for (uint32_t k = 0; k < ch; ++k)
                x[i * ch + k] = static_cast<float>(0.05 * std::sin(2.0 * kPi * (300.0 + 150.0 * k) * i / kFs));
        const auto plain = render(x, nullptr);
        const auto swapped_options = output_record(0, 0, 0, 1), mono_options = output_record(0, 0, 1, 0);
        const auto swapped = render(x, &swapped_options), mono = render(x, &mono_options);
        if (plain.empty() || swapped.empty() || mono.empty()) return false;
        // Gain of input channel j's tone heard on output channel k, against the same tone without options.
        double worst = 0.0;
        for (uint32_t k = 0; k < ch; ++k) {
            for (uint32_t j = 0; j < ch; ++j) {
                const double hz = 300.0 + 150.0 * j, reference = amplitude(plain, j, hz);
                const bool paired = layout.partner[k] != k;
                const double swap_expected = j == layout.partner[k] ? 1.0 : 0.0;
                const double mono_expected = paired ? (j == k || j == layout.partner[k] ? 0.5 : 0.0) : (j == k ? 1.0 : 0.0);
                worst = std::max({worst, std::abs(amplitude(swapped, k, hz) / reference - swap_expected),
                                  std::abs(amplitude(mono, k, hz) / reference - mono_expected)});
            }
        }
        const bool good = worst < 0.02;
        std::printf("[%s Output %s] swap and mono act on the left/right pairs only; worst gain error %.4f\n",
                    good ? "OK" : "FAIL", layout.name, worst);
        ok = ok && good;
    }
    return ok;
}

// API validation of the output options: null pointers, balance outside -100..100, loudness outside 0..100, mono or swap
// outside 0..1, ceilings of 0 or below -12 dBTP and a nonzero reserved field are refused with -1 and leave the previous
// options in force; the shared helpers valid, is_default and sanitize (clamps wild values, clears reserved) agree.
bool check_output_contract() {
    auto e = peq_engine();
    if (!e) return false;
    const auto good = output_record(-20, 30, 1, 1, -30);
    bool ok = maximus_set_output_options(e.get(), &good) == 0 && maximus_set_output_options(nullptr, &good) == -1 &&
              maximus_set_output_options(e.get(), nullptr) == -1;
    const MaximusOutputOptions bad[] = {output_record(101, 0, 0, 0),  output_record(-101, 0, 0, 0), output_record(0, -1, 0, 0),
                                        output_record(0, 101, 0, 0),  output_record(0, 0, 2, 0),    output_record(0, 0, 0, -1),
                                        output_record(0, 0, 0, 0, 0), output_record(0, 0, 0, 0, -121)};
    for (const auto& o : bad) ok = maximus_set_output_options(e.get(), &o) == -1 && ok;
    MaximusOutputOptions reserved = maximus_output::defaults;
    reserved.reserved[2] = 1;
    ok = maximus_set_output_options(e.get(), &reserved) == -1 && ok;

    // A refused record leaves the previous options in force (a ceiling of -3 dBTP here).
    const auto x = tones_input({1000}, 0.99, kFs / 2);
    const auto ceiling = output_record(0, 0, 0, 0, -30);
    auto engine = peq_engine();
    std::vector<float> y(x.size(), 0.0f);
    const bool rendered = engine && maximus_set_output_options(engine.get(), &ceiling) == 0 &&
                          maximus_set_output_options(engine.get(), &bad[6]) == -1 && peq_render(engine.get(), x, y, 0, kFs / 2);
    double peak = 0.0;
    for (const float v : y) peak = std::max(peak, static_cast<double>(std::abs(v)));
    ok = ok && rendered && peak <= std::pow(10.0, -30 / 200.0) + 1e-6;

    // The helpers every layer shares.
    ok = maximus_output::valid(maximus_output::defaults) && maximus_output::is_default(maximus_output::defaults) &&
         !maximus_output::valid(bad[0]) && ok;
    MaximusOutputOptions wild = output_record(900, -5, 7, -3, 5);
    wild.reserved[0] = 9;
    maximus_output::sanitize(wild);
    ok = maximus_output::valid(wild) && wild.balance == 100 && wild.loudness == 0 && wild.mono == 1 && wild.swap == 1 &&
         wild.ceiling_tenths == -1 && ok;
    std::printf("[%s Output contract] invalid records are refused and leave the engine unchanged; peak %.4f\n",
                ok ? "OK" : "FAIL", peak);
    return ok;
}

// Runs the five output options checks; every check runs even if an earlier one failed.
bool check_output_options() {
    bool ok = check_output_channels();
    ok = check_output_loudness() && ok;
    ok = check_output_ceiling() && ok;
    ok = check_output_multichannel() && ok;
    ok = check_output_contract() && ok;
    return ok;
}

// Runs the nine My room checks; every check runs even if an earlier one failed.
bool check_my_room() {
    bool ok = check_room_contract();
    ok = check_room_layout_contract() && ok;
    ok = check_room_reverb() && ok;
    ok = check_room_geometry() && ok;
    ok = check_room_alignment() && ok;
    ok = check_room_span() && ok;
    ok = check_room_isolation() && ok;
    ok = check_room_motion() && ok;
    ok = check_room_fuzz() && ok;
    return ok;
}

} // namespace

// Exit codes: 1 engine creation failed, 2 the live nominal or NaN stress run failed, 3 one of the DSP checks failed.
int main() {
    MaximusConfig cfg{};
    cfg.sample_rate        = 48000;
    cfg.max_block_frames   = 256;
    cfg.output_mode        = MAXIMUS_OUTPUT_BINAURAL;
    cfg.profile            = MAXIMUS_PROFILE_IMMERSION;
    cfg.true_peak_limit_db = -1.0f;
    cfg.real_room_rt60_s   = 0.35f;
    cfg.sensor_uncertainty = 0.08f;

    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> eng(maximus_create(&cfg), maximus_destroy);
    if (!eng) {
        std::printf("[FAIL] Cannot create MaximusEngine\n");
        return 1;
    }

    std::vector<float> in(256 * 2), out(256 * 2);
    const auto process = [&] {
        if (maximus_process_stereo_f32(eng.get(), in.data(), out.data(), 256) != 0 ||
            !std::all_of(out.begin(), out.end(), [](float x) { return std::isfinite(x); })) {
            std::fprintf(stderr, "[FAIL] Processing failed or output is not finite.\n");
            return false;
        }
        return true;
    };

    // Nominal run: 80 blocks of a two tone stereo signal paced at 5 ms per block, all finite and all counted.
    for (int b = 0; b < 80; ++b) {
        for (int n = 0; n < 256; ++n) {
            float t = static_cast<float>(b * 256 + n) / 48000.0f;
            in[2 * n]     = 0.30f * std::sin(2.0f * 3.14159265f * 440.0f * t);
            in[2 * n + 1] = 0.30f * std::sin(2.0f * 3.14159265f * 554.37f * t);
        }
        if (!process()) return 2;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    MaximusTelemetry tel{};
    maximus_get_telemetry(eng.get(), &tel);
    if (tel.processed_blocks != 80) {
        std::fprintf(stderr, "[FAIL] Wrong number of processed blocks.\n");
        return 2;
    }
    std::printf("[OK Nominal] Blocks=%llu | Width=%.3f | Ext=%.3f | Dlg=%.3f | f_lock=%.1f Hz | CB=%.1f us | Watchdog=%u\n",
        (unsigned long long)tel.processed_blocks,
        tel.current_width, tel.current_externalization, tel.current_dialogue_gain,
        tel.current_f_lock_hz, tel.last_callback_us, tel.watchdog_triggers);

    // Stress: a block holding a NaN and an infinity must come out silent at those samples and be counted by exactly one
    // watchdog trigger; the engine then stays in its safe fallback blend for the following blocks.
    const auto triggers_before = tel.watchdog_triggers;
    in[10] = std::numeric_limits<float>::quiet_NaN();
    in[13] = std::numeric_limits<float>::infinity();
    if (!process()) return 2;
    maximus_get_telemetry(eng.get(), &tel);
    if (tel.watchdog_triggers != triggers_before + 1 ||
        out[10] != 0.0f || out[11] != 0.0f || out[12] != 0.0f || out[13] != 0.0f) {
        std::fprintf(stderr, "[FAIL] The invalid block was not neutralized and reported.\n");
        return 2;
    }
    in[10] = in[13] = 0.0f;
    for (int b = 0; b < 20; ++b) {
        if (!process()) return 2;
    }

    maximus_get_telemetry(eng.get(), &tel);
    if (!(tel.safe_fallback_blend > 0.0f && tel.safe_fallback_blend <= 1.0f)) {
        std::fprintf(stderr, "[FAIL] The safe fallback is not active.\n");
        return 2;
    }
    std::printf("[OK Stress NaN/Inf] Watchdog=%u | SafeBlend=%.3f\n",
        tel.watchdog_triggers, tel.safe_fallback_blend);

    // The offline DSP checks: all of them always run so that one failing run lists every broken behavior.
    bool ok = check_binaural_cues();
    ok = check_scene() && ok;
    ok = check_god_and_tubes() && ok;
    ok = check_preamp_delay() && ok;
    ok = check_god_positions() && ok;
    ok = check_limiter(MAXIMUS_OUTPUT_SPEAKERS, "Speakers") && ok;
    ok = check_limiter(MAXIMUS_OUTPUT_TRANSAURAL, "Transaural") && ok;
    ok = check_inter_sample_limiter(12000.0, kPi / 4.0) && ok;
    ok = check_inter_sample_limiter(12000.0, 0.0) && ok;
    ok = check_inter_sample_limiter(18000.0, kPi / 6.0) && ok;
    ok = check_inter_sample_limiter(20000.0, kPi / 4.0) && ok;
    ok = check_transaural_side() && ok;
    ok = check_dialogue() && ok;
    ok = check_user_sound() && ok;
    ok = check_effects() && ok;
    ok = check_effect_rack() && ok;
    ok = check_multichannel() && ok;
    ok = check_parametric_eq() && ok;
    ok = check_output_options() && ok;
    ok = check_golden() && ok;
    ok = check_my_room() && ok;
    return ok ? 0 : 3;
}