// Implementation of the spectrum analysis declared in SpectrumAnalysis.h: converts FFT bins into the 64 display bands
// of the visualizer (Analyzer) and into the equalizer band meters (BandMeter). Pure math, no Win32 calls except
// pulling samples from the loopback capture; all state lives in the objects, so it is not thread safe.
#include "SpectrumAnalysis.h"

#include <algorithm>

namespace maximus_studio::audio {

// Builds the band table for a sample rate: log-spaced edges from 30 Hz up to 16 kHz (or 95 percent of Nyquist),
// the FFT bin range of each band and the interpolation position used when a band is narrower than one bin.
void Analyzer::Prepare(DWORD rate) {
    rate_ = rate;
    const float nyquist = rate * 0.5f;
    const float lowest = 30.0f, highest = std::min(16000.0f, nyquist * 0.95f);
    const float perBin = static_cast<float>(rate) / kFftSize;
    for (int b = 0; b < kBands; ++b) {
        Band& band = bands_[b];
        const float f0 = lowest * std::pow(highest / lowest, static_cast<float>(b) / kBands);
        const float f1 = lowest * std::pow(highest / lowest, static_cast<float>(b + 1) / kBands);
        band.center = std::sqrt(f0 * f1);
        // +3 dB per octave around 1 kHz: pink-like music would otherwise show the bass far above the treble.
        band.tilt = 3.0f * std::log2(band.center / 1000.0f);
        band.lo = static_cast<int>(f0 / perBin);
        band.hi = static_cast<int>(f1 / perBin);
        band.narrow = band.hi - band.lo <= 1;
        // Keep the interpolation pair (bin, bin + 1) inside the usable FFT range; blend is the fractional part.
        const float position = std::clamp(band.center / perBin, 1.0f, kFftSize / 2.0f - 2.0f);
        band.bin = static_cast<int>(position);
        band.blend = position - band.bin;
        band.lo = std::max(band.lo, 1);
        // Skip the DC bin; hi is an exclusive bound capped at the Nyquist bin.
        band.hi = std::min(band.hi, kFftSize / 2);
    }
}

// One analysis frame. Steps: FFT, per-band magnitude to dB to 0..1 target, attack/release smoothing, peak hold,
// bass/energy summaries, history row every kHistoryStep, then the triggered oscilloscope trace.
void Analyzer::Update(const Samples& samples, DWORD rate, float dt) {
    fft_.Run(samples);
    if (rate != rate_) Prepare(rate);
    float lowSum = 0.0f, sum = 0.0f;
    int bassBands = 0;
    for (int b = 0; b < kBands; ++b) {
        const Band& band = bands_[b];
        float magnitude = 0.0f;
        if (band.narrow) { // band narrower than one FFT bin: interpolate at the center
            magnitude = fft_.magnitude(band.bin) * (1 - band.blend) + fft_.magnitude(band.bin + 1) * band.blend;
        } else {
            for (int i = band.lo; i < band.hi; ++i) magnitude = std::max(magnitude, fft_.magnitude(i));
        }
        // Peak amplitude (Hann window: coherent gain 1/2), then a +3 dB/octave tilt to balance the display.
        const float db = 20.0f * std::log10(magnitude * 4.0f / kFftSize + 1e-9f) + band.tilt;
        // -66..-6 dB (60 dB of range) maps to 0..1.
        const float target = std::clamp((db + 66.0f) / 60.0f, 0.0f, 1.0f);
        // Attack is fast (about 28 per second), release linear at 1.4 levels per second: bars jump up and fall gently.
        float& v = level[b];
        v = target > v ? v + (target - v) * std::min(1.0f, dt * 28.0f) : std::max(target, v - dt * 1.4f);
        // Peak marker: follows new highs, stays 0.45 s, then falls at 0.7 levels per second.
        float& p = peak[b];
        if (v >= p) { p = v; hold_[b] = 0.45f; }
        else if (hold_[b] > 0) hold_[b] -= dt;
        else p = std::max(v, p - dt * 0.7f);
        sum += v;
        if (band.center < 160.0f) { lowSum += v; ++bassBands; }
    }
    // Bass is a smoothed mean of the bands below 160 Hz; energy (next line) is the mean over all bands.
    bass += ((bassBands ? lowSum / bassBands : 0.0f) - bass) * std::min(1.0f, dt * 12.0f);
    energy = sum / kBands;
    // Push the current levels into the history ring once per kHistoryStep; since_ keeps the remainder so the
    // scroll phase stays continuous.
    since_ += dt;
    if (since_ >= kHistoryStep) {
        since_ = std::fmod(since_, kHistoryStep);
        newest_ = (newest_ + 1) % kHistory;
        history_[newest_] = level;
    }
    // Oscilloscope: trigger on a rising zero crossing for a stable trace.
    int start = kFftSize - kWavePoints;
    for (int i = kFftSize - kWavePoints - 1; i > kFftSize - 2 * kWavePoints; --i) {
        if (samples[i] <= 0.0f && samples[i + 1] > 0.0f) { start = i; break; }
    }
    float loudest = 0.0f;
    for (int i = 0; i < kWavePoints; ++i) {
        wave[i] = samples[start + i];
        loudest = std::max(loudest, std::abs(wave[i]));
    }
    // Auto-gain: scale quiet material up to full height, but never boost beyond 4x (loudest is floored at 0.25).
    waveGain += (1.0f / std::max(0.25f, loudest) - waveGain) * std::min(1.0f, dt * 3.0f);
}

void Analyzer::Clear() {
    level.fill(0.0f);
    peak.fill(0.0f);
    hold_.fill(0.0f);
    wave.fill(0.0f);
    for (auto& row : history_) row.fill(0.0f);
    bass = energy = since_ = 0.0f;
    waveGain = 1.0f;
}

bool BandMeter::Measure(Loopback& capture, int bands, float* levels, const SpectrumCurve* curve) {
    // Snapshot overwrites the rate with the capture format (48 kHz until a device has been opened) and returns false
    // when no sound arrived recently, in which case nothing is measured.
    DWORD rate = 48000;
    return capture.Snapshot(samples_, rate) && Measure(samples_, rate, bands, levels, curve);
}

bool BandMeter::Measure(const Block<kEqFftSize>& samples, DWORD rate, int bands, float* levels, const SpectrumCurve* curve) {
    if (rate < 8000) return false;
    fft_.Run(samples);
    perBin_ = static_cast<double>(rate) / kEqFftSize;
    nyquist_ = rate * 0.5;
    // Equalizer centers are log-spaced by a fixed ratio; each band extends half that ratio on both sides.
    const double half = std::sqrt(std::pow(1000.0, 1.0 / (bands - 1)));
    for (int b = 0; b < bands; ++b) {
        const double center = maximus_eq::band_hz(b, bands);
        levels[b] = Level(center, half);
    }
    // Optional smoothed curve: points log-spaced between lowHz and highHz, each measured over a 1/6 octave window
    // (half step of 2^(1/12)).
    if (curve && curve->levels && curve->points >= 2 && curve->lowHz > 0 && curve->highHz > curve->lowHz) {
        const double sixth = std::pow(2.0, 1.0 / 12.0), ratio = curve->highHz / curve->lowHz;
        for (int p = 0; p < curve->points; ++p)
            curve->levels[p] = Level(curve->lowHz * std::pow(ratio, static_cast<double>(p) / (curve->points - 1)), sixth);
    }
    return true;
}

float BandMeter::Level(double center, double half) const {
    // Highest bin used (just below Nyquist); bin 0 is DC and never counted.
    constexpr int top = kEqFftSize / 2 - 1;
    // Power of a full-scale sine after the Hann window, summed over its bins: the 0 dB reference.
    constexpr double fullScale = 3.0 * kEqFftSize * kEqFftSize / 32.0;
    if (center >= nyquist_) return 0.0f;
    const int lo = std::clamp(static_cast<int>(std::ceil(center / half / perBin_)), 1, top);
    const int hi = std::clamp(static_cast<int>(std::floor(center * half / perBin_)), 1, top);
    double power = 0.0;
    if (hi < lo) power = fft_.power(std::clamp(static_cast<int>(std::lround(center / perBin_)), 1, top));
    else for (int i = lo; i <= hi; ++i) power += fft_.power(i);
    const double db = 10.0 * std::log10(power / fullScale + 1e-12);
    return static_cast<float>(std::clamp((db + 60.0) / 60.0, 0.0, 1.0));
}

} // namespace maximus_studio::audio
