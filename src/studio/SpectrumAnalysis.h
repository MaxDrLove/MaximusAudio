#pragma once
// Audio spectrum analysis shared by the visualizer pages and the equalizer.
// Two independent FFT consumers read the same loopback capture ring (see LoopbackCapture.h):
//   - Analyzer: 64 log-spaced bands, smoothed levels, peak hold, history rows and an oscilloscope trace.
//   - BandMeter: per-equalizer-band levels (plus an optional smoothed curve) with a longer FFT for bass resolution.
// Both are plain value objects without locking; the Visualizer page owns one of each and drives them from its own
// update path, so they must not be shared between threads.
#include "LoopbackCapture.h"

#include <cmath>
#include <complex>
#include <numbers>

namespace maximus_studio::audio {

inline constexpr int kFftSize = 2048;   // visualizer: 43 ms at 48 kHz, responsive
inline constexpr int kEqFftSize = 8192; // equalizer bands: 5.9 Hz per bin at 48 kHz, separates neighboring bass bands
// Display bands for the visualizer, oscilloscope length and the number of past spectra (Cascade and Waves) kept.
inline constexpr int kBands = 64;
inline constexpr int kWavePoints = 512;
inline constexpr int kHistory = 128;          // past spectra (Cascade, Waves): 6.4 s
inline constexpr float kHistoryStep = 0.05f;  // one row every 50 ms
using Samples = Block<kFftSize>;
static_assert(kEqFftSize <= Loopback::kRingSize);

// In-place radix-2 FFT of a Hann-windowed block (coherent gain 1/2).
template<int N> class Fft {
public:
    static_assert(N >= 2 && (N & (N - 1)) == 0);
    // Precomputes the Hann window, the first half of the twiddle factors e^(-2 pi i k / N) and the bit-reversal permutation.
    Fft() {
        for (int i = 0; i < N; ++i) window_[i] = 0.5f - 0.5f * std::cos(2 * std::numbers::pi_v<float> * i / (N - 1));
        for (int i = 0; i < N / 2; ++i) twiddle_[i] = std::polar(1.0f, -2 * std::numbers::pi_v<float> * i / N);
        for (int i = 0, j = 0; i < N; ++i) {
            reverse_[i] = j;
            int bit = N >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j |= bit;
        }
    }

    // Iterative decimation-in-time FFT: samples go to bit-reversed slots, then log2(N) butterfly passes double the
    // transform length (len) each time. Only bins 0..N/2 are meaningful for real input.
    void Run(const Block<N>& samples) {
        for (int i = 0; i < N; ++i) bins_[reverse_[i]] = samples[i] * window_[i];
        for (int len = 2; len <= N; len <<= 1) {
            const int half = len / 2, step = N / len;
            for (int i = 0; i < N; i += len) {
                for (int k = 0; k < half; ++k) {
                    const auto t = twiddle_[k * step] * bins_[i + k + half];
                    bins_[i + k + half] = bins_[i + k] - t;
                    bins_[i + k] += t;
                }
            }
        }
    }
    // Results of the last Run(): linear amplitude and squared amplitude of bin i (bin width = rate / N).
    float magnitude(int i) const { return std::abs(bins_[i]); }
    float power(int i) const { return std::norm(bins_[i]); }

private:
    std::array<float, N> window_{};
    std::array<std::complex<float>, N / 2> twiddle_{};
    std::array<int, N> reverse_{};
    std::array<std::complex<float>, N> bins_{};
};

// Visualizer spectrum on kBands logarithmic bands (30 Hz..16 kHz): levels 0..1 with fast attack and slow release,
// held peaks, history (Cascade, Waves) and a triggered waveform for the oscilloscope.
class Analyzer {
public:
    // One frame: samples = newest kFftSize mono samples, rate in Hz, dt = seconds since the previous call (drives
    // the attack/release smoothing, peak fall and history cadence).
    void Update(const Samples& samples, DWORD rate, float dt);
    // Resets all levels, peaks, history and the waveform (used when the capture is stopped and nothing is drawn).
    void Clear();

    // Spectrum recorded `age` rows ago (0 = newest); phase: progress toward the next row (0..1).
    const std::array<float, kBands>& past(int age) const { return history_[(newest_ + kHistory - age % kHistory) % kHistory]; }
    float phase() const { return since_ / kHistoryStep; }

    // level/peak: 0..1 per band; wave: kWavePoints samples of the oscilloscope trace; bass: smoothed 0..1 level of the
    // bands below 160 Hz; energy: mean band level; waveGain: auto-gain factor that keeps the trace readable.
    std::array<float, kBands> level{}, peak{};
    std::array<float, kWavePoints> wave{};
    float bass = 0.0f, energy = 0.0f, waveGain = 1.0f;

private:
    // Band edges and tilt for one sample rate, so that a frame does not recompute them.
    struct Band {
        float center, tilt, blend;
        int lo, hi, bin;
        bool narrow;
    };
    void Prepare(DWORD rate);

    Fft<kFftSize> fft_;
    DWORD rate_ = 0;
    std::array<Band, kBands> bands_{};
    // hold_: seconds left before a peak starts to fall. history_ is a ring buffer; newest_ indexes the latest row.
    std::array<float, kBands> hold_{};
    std::array<std::array<float, kBands>, kHistory> history_{};
    int newest_ = 0;
    float since_ = 0.0f;
};

// Level of each equalizer band (center band_hz, edges halfway to the neighbors in octaves) and, on request, a continuous
// spectrum smoothed to 1/6 octave: band power relative to that of a full-scale sine (3 N^2 / 32 with the Hann window),
// then -60..0 dB mapped to 0..1. A band narrower than one FFT bin takes the nearest bin; 0 beyond Nyquist. A single FFT
// serves both measurements.
class BandMeter {
public:
    // Latest capture samples; false without recent sound.
    bool Measure(Loopback& capture, int bands, float* levels, const SpectrumCurve* curve);
    // Given block; false if rate < 8 kHz.
    bool Measure(const Block<kEqFftSize>& samples, DWORD rate, int bands, float* levels, const SpectrumCurve* curve);

private:
    // Power in [center / half, center * half], mapped to 0..1.
    float Level(double center, double half) const;

    // Hz per FFT bin and Nyquist frequency of the last measured block (defaults assume 48 kHz).
    double perBin_ = 48000.0 / kEqFftSize, nyquist_ = 24000.0;
    Block<kEqFftSize> samples_{};
    Fft<kEqFftSize> fft_;
};

} // namespace maximus_studio::audio
