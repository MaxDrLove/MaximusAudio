// Acoustic measurement engine of Auto EQ: plays a stepped sine sweep on one output, records it with a microphone and
// turns the recording into a frequency response curve (the input of the optimizer in AutoEq.h). Also provides the quick
// output and microphone checks used by the test dialogs (AutoEqDevices.cpp).
// Both streams are WASAPI shared-mode streams (48 kHz, mono capture / stereo render, converted by Windows). The
// functions block until finished, so they run on a worker thread with COM initialized, never on the UI thread; the
// cancel flag and the percent counter are the only things shared with the dialog.
// Signal layout of the stimulus, in frames at kRate:
//   kLead silence | kMarker pilot at 1 kHz | kGap silence | one tone of kStep frames per band, lowest band first.
#include "AutoEqMeasurement.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <cstring>

namespace maximus_studio::measurement {
namespace {
constexpr double kTau = 2.0 * std::numbers::pi;
// Measurement frequencies in Hz: the standard third-octave centres from 63 Hz to 16 kHz (25 bands).
constexpr double kFrequencies[]{63, 80, 100, 125, 160, 200, 250, 315, 400, 500, 630, 800, 1000,
                                1250, 1600, 2000, 2500, 3150, 4000, 5000, 6300, 8000, 10000, 12500, 16000};

// Linear amplitude (full scale = 1) of the component at `hz` in `data`, sampled at kRate.
double Amplitude(std::span<const float> data, double hz) {
    // Hann-windowed quadrature detector: insensitive to propagation phase; rejects adjacent frequencies.
    double re = 0, im = 0, weight = 0;
    const double step = kTau * hz / kRate;
    for (size_t i = 0; i < data.size(); ++i) {
        const double w = 0.5 - 0.5 * std::cos(kTau * i / data.size());
        re += w * data[i] * std::cos(step * i);
        im += w * data[i] * std::sin(step * i);
        weight += w;
    }
    return 2.0 * std::hypot(re, im) / weight;
}

// One WASAPI shared-mode stream on a chosen endpoint. Open asks for kRate float samples and lets Windows convert
// from the device mix format; rate keeps the device own mix rate, which limits the usable bands. The destructor
// stops the stream if it was started.
using Microsoft::WRL::ComPtr;
struct Stream {
    ComPtr<IAudioClient> client;
    DWORD rate{};
    bool started = false;
    ~Stream() { if (started) client->Stop(); }
    HRESULT Open(IMMDeviceEnumerator* enumerator, const std::wstring& id, WORD channels) {
        ComPtr<IMMDevice> device;
        HRESULT hr = enumerator->GetDevice(id.c_str(), &device);
        if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                                                 reinterpret_cast<void**>(client.GetAddressOf()));
        WAVEFORMATEX* mix = nullptr;
        if (SUCCEEDED(hr)) hr = client->GetMixFormat(&mix);
        if (FAILED(hr)) return hr;
        rate = mix->nSamplesPerSec;
        CoTaskMemFree(mix);
        if (rate < 8000 || rate > 768000) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        const WAVEFORMATEX format{WAVE_FORMAT_IEEE_FLOAT, channels, kRate, kRate * channels * 4UL,
                            static_cast<WORD>(channels * 4), 32, 0};
        // Buffer duration is in 100 ns units: 100 ms.
        return client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                  AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY |
                                      AUDCLNT_STREAMFLAGS_NOPERSIST,
                                  1000000, 0, &format, nullptr);
    }
    HRESULT Start() { HRESULT hr = client->Start(); started = SUCCEEDED(hr); return hr; }
};

// Writes `count` frames of the stimulus (same value on both channels) into the render buffer and advances `written`,
// the index of the next stimulus frame. Frames past the end of the stimulus are silence.
HRESULT FillRender(IAudioRenderClient* render, UINT32 count, size_t& written, std::span<const double> bands) {
    BYTE* bytes{};
    HRESULT hr = render->GetBuffer(count, &bytes);
    if (FAILED(hr)) return hr;
    auto* data = reinterpret_cast<float*>(bytes);
    for (UINT32 i = 0; i < count; ++i) {
        const float v = Stimulus(written++, bands);
        data[i * 2] = data[i * 2 + 1] = v;
    }
    return render->ReleaseBuffer(count, 0);
}

// Pulls captured packets until `frames` frames were received or the queue is empty, passing each one to
// consume(data, count); data is null for a silent packet. Returns Discontinuity when the driver reports lost
// data after the first packet, because a gap would shift every later band out of its time slot.
// A silent WASAPI packet can have a null data pointer. Release even a final partial or discontinuous packet.
template <typename Consume>
Take Drain(IAudioCaptureClient* capture, size_t& received, size_t frames, Consume consume, HRESULT& error) {
    UINT32 packet{};
    while (received < frames && SUCCEEDED(error = capture->GetNextPacketSize(&packet)) && packet) {
        BYTE* data{};
        DWORD flags{};
        error = capture->GetBuffer(&data, &packet, &flags, nullptr, nullptr);
        if (FAILED(error)) return Take::AudioError;
        const bool lost = received && (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY);
        const size_t n = std::min<size_t>(packet, frames - received);
        consume(flags & AUDCLNT_BUFFERFLAGS_SILENT ? nullptr : reinterpret_cast<const float*>(data), n);
        received += n;
        error = capture->ReleaseBuffer(packet);
        if (FAILED(error)) return Take::AudioError;
        if (lost) return Take::Discontinuity;
    }
    return FAILED(error) ? Take::AudioError : Take::Ok;
}
}

// Bands to measure: the standard centres that stay below 0.45 of the lower of the two device rates,
// so the highest tones are not near the Nyquist limit of either stream.
std::vector<double> Bands(DWORD outputRate, DWORD inputRate) {
    std::vector<double> bands;
    for (double f : kFrequencies)
        if (f <= 0.45 * std::min(outputRate, inputRate)) bands.push_back(f);
    return bands;
}

// Sample `frame` of the stimulus (see the layout in the file header). The pilot and every band tone get a raised-cosine
// fade of 720 frames (15 ms) at both ends so switching does not click or splash energy into neighbouring bands.
float Stimulus(size_t frame, std::span<const double> bands) {
    if (frame < kLead) return 0;
    frame -= kLead;
    double hz = 1000;
    size_t length = kMarker;
    if (frame >= kMarker) {
        if (frame < kMarker + kGap) return 0;
        frame -= kMarker + kGap;
        if (frame / kStep >= bands.size()) return 0;
        hz = bands[frame / kStep];
        frame %= kStep;
        length = kStep;
    }
    const double fade = std::min<size_t>({frame, length - 1 - frame, 720}) / 720.0;
    return static_cast<float>(0.0158489 * (0.5 - 0.5 * std::cos(std::numbers::pi * fade)) *
                              std::sin(kTau * hz * frame / kRate)); // -36 dBFS peak
}

// Converts a recording of the stimulus into a response curve (frequency in Hz, level in dB relative to full scale).
// Steps: reject clipping, estimate the noise from the lead-in silence, find the 1 kHz pilot to align time, then measure
// each band twice (two quarter-step windows after the settling time). A band is kept only when both readings are at
// least 12 dB above the noise and agree within 3 dB. Holes in the middle are refused rather than interpolated.
Take Analyze(std::span<const float> recording, std::span<const double> bands, maximus_autoeq::Curve& response) {
    if (bands.size() < maximus_autoeq::kMinPoints || recording.size() < kLead + kMarker + kGap + bands.size() * kStep)
        return Take::NoReference;
    if (std::ranges::any_of(recording, [](float x) { return !std::isfinite(x) || std::abs(x) >= 0.999f; }))
        return Take::Clipped;
    constexpr size_t hop = kRate / 50;
    const auto quiet = recording.subspan(hop, kLead / 2);
    // The room may be noisy: the floor is 4 times (12 dB above) the 1 kHz level heard before the sweep, never below -90 dBFS.
    const double floor = std::max(0.00003, 4 * Amplitude(quiet, 1000));
    size_t marker = 0;
    // Look for a sustained 1 kHz pilot followed by its quiet gap, not just any transient near the start.
    for (size_t i = kLead / 2; i <= kLead + kRate; i += hop) {
        const double start = Amplitude(recording.subspan(i, hop), 1000);
        if (start < floor || Amplitude(recording.subspan(i + kMarker * 3 / 4, hop), 1000) < floor ||
            Amplitude(recording.subspan(i + kMarker + kGap / 2, hop), 1000) > start / 3) continue;
        marker = i;
        break;
    }
    if (!marker) return Take::NoReference;
    maximus_autoeq::Curve curve;
    bool gap = false;
    for (size_t i = 0; i < bands.size(); ++i) {
        const size_t offset = marker + kMarker + kGap + i * kStep + kStep / 4;
        if (offset + kStep / 2 > recording.size()) return Take::PoorSignal;
        const double hz = bands[i];
        const double a = Amplitude(recording.subspan(offset, kStep / 4), hz);
        const double b = Amplitude(recording.subspan(offset + kStep / 4, kStep / 4), hz);
        const double noise = std::max(0.00001, Amplitude(quiet, hz));
        if (std::min(a, b) < 4 * noise || std::max(a, b) > 1.42 * std::min(a, b)) {
            gap = !curve.empty();
            continue;
        }
        if (gap) return Take::PoorSignal; // Do not interpolate across an unmeasured hole.
        curve.hz.push_back(hz);
        curve.db.push_back(20 * std::log10((a + b) / 2));
    }
    if (curve.hz.size() < maximus_autoeq::kMinPoints) return Take::PoorSignal;
    response = std::move(curve);
    return Take::Ok;
}

// Full measurement of one output with one microphone: opens both streams, plays the stimulus while recording, then
// analyzes. Blocks for the length of the sweep plus about a second; progress is published in `percent` and `cancel`
// is polled every few milliseconds. On success `device` receives the curve and the output mix rate.
Take Sample(const std::wstring& output, const std::wstring& input, const std::atomic_bool& cancel,
            std::atomic_int& percent, Device& device, HRESULT& error) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    Stream out, mic;
    ComPtr<IAudioRenderClient> render;
    ComPtr<IAudioCaptureClient> capture;
    error = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(error)) error = out.Open(enumerator.Get(), output, 2);
    if (SUCCEEDED(error)) error = mic.Open(enumerator.Get(), input, 1);
    if (SUCCEEDED(error)) error = out.client->GetService(IID_PPV_ARGS(&render));
    if (SUCCEEDED(error)) error = mic.client->GetService(IID_PPV_ARGS(&capture));
    UINT32 capacity{};
    if (SUCCEEDED(error)) error = out.client->GetBufferSize(&capacity);
    if (FAILED(error)) return Take::AudioError;
    const auto bands = Bands(out.rate, mic.rate);
    // Recording lasts the whole stimulus plus one second (kRate frames) of tail for the slowest path delay.
    const size_t frames = kLead + kMarker + kGap + bands.size() * kStep + kRate;
    size_t written = 0;
    std::vector<float> samples;
    samples.reserve(frames);
    if (cancel) return Take::Cancelled;
    // The buffer is prefilled so the output never starts empty; the microphone starts first so the whole stimulus is captured.
    error = FillRender(render.Get(), capacity, written, bands);
    if (SUCCEEDED(error)) error = mic.Start();
    if (SUCCEEDED(error) && !cancel) error = out.Start();
    if (cancel) return Take::Cancelled;
    if (FAILED(error)) return Take::AudioError;
    const auto deadline = GetTickCount64() + 5000 + frames * 1000 / kRate;
    size_t received = 0;
    while (received < frames) {
        if (cancel) return Take::Cancelled;
        if (GetTickCount64() >= deadline) { error = HRESULT_FROM_WIN32(ERROR_TIMEOUT); return Take::AudioError; }
        UINT32 queued{};
        error = out.client->GetCurrentPadding(&queued);
        // An empty render queue before the stimulus is almost over means an underrun: the timing would be wrong.
        if (SUCCEEDED(error) && !queued && written < frames - kRate) return Take::Discontinuity;
        if (SUCCEEDED(error) && queued < capacity) error = FillRender(render.Get(), capacity - queued, written, bands);
        if (FAILED(error)) return Take::AudioError;
        const auto packet = Drain(capture.Get(), received, frames, [&](const float* data, size_t n) {
            const auto start = samples.size();
            samples.resize(start + n);
            if (data) std::memcpy(samples.data() + start, data, n * sizeof(float));
        }, error);
        if (packet != Take::Ok) return packet;
        percent = static_cast<int>(100 * samples.size() / frames);
        Sleep(4);
    }
    Device measured{out.rate};
    const auto result = Analyze(samples, bands, measured.response);
    if (result == Take::Ok && !cancel) device = std::move(measured);
    return cancel ? Take::Cancelled : result;
}

// Plays only the lead-in and the 1 kHz pilot (about 0.9 s) on the output, without any microphone.
// Ok means the tone was fully played, not that it was heard.
Take TestOutput(const std::wstring& output, const std::atomic_bool& cancel, HRESULT& error) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    Stream out;
    ComPtr<IAudioRenderClient> render;
    error = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(error)) error = out.Open(enumerator.Get(), output, 2);
    if (SUCCEEDED(error)) error = out.client->GetService(IID_PPV_ARGS(&render));
    UINT32 capacity{};
    if (SUCCEEDED(error)) error = out.client->GetBufferSize(&capacity);
    if (FAILED(error)) return Take::AudioError;
    constexpr size_t frames = kLead + kMarker;
    size_t written = 0;
    if (cancel) return Take::Cancelled;
    error = FillRender(render.Get(), static_cast<UINT32>(std::min<size_t>(capacity, frames)), written, {});
    if (SUCCEEDED(error) && !cancel) error = out.Start();
    const auto deadline = GetTickCount64() + 4000;
    while (SUCCEEDED(error) && !cancel) {
        UINT32 queued{};
        error = out.client->GetCurrentPadding(&queued);
        if (FAILED(error)) break;
        if (!queued && written == frames) return Take::Ok;
        if (GetTickCount64() >= deadline) { error = HRESULT_FROM_WIN32(ERROR_TIMEOUT); break; }
        if (queued < capacity && written < frames)
            error = FillRender(render.Get(), static_cast<UINT32>(std::min<size_t>(capacity - queued, frames - written)), written, {});
        Sleep(4);
    }
    return cancel ? Take::Cancelled : Take::AudioError;
}

// Records two seconds from the microphone and reports the linear peak (full scale = 1). Clipped when the peak is
// at full scale, PoorSignal when the input is digital silence (muted or wrong device).
Take TestMicrophone(const std::wstring& input, const std::atomic_bool& cancel, float& peak, HRESULT& error) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    Stream mic;
    ComPtr<IAudioCaptureClient> capture;
    error = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(error)) error = mic.Open(enumerator.Get(), input, 1);
    if (SUCCEEDED(error)) error = mic.client->GetService(IID_PPV_ARGS(&capture));
    if (cancel) return Take::Cancelled;
    if (SUCCEEDED(error)) error = mic.Start();
    if (FAILED(error)) return Take::AudioError;
    peak = 0;
    size_t received = 0;
    constexpr size_t frames = 2 * kRate;
    const auto deadline = GetTickCount64() + 5000;
    while (received < frames) {
        if (cancel) return Take::Cancelled;
        if (GetTickCount64() >= deadline) { error = HRESULT_FROM_WIN32(ERROR_TIMEOUT); return Take::AudioError; }
        const auto packet = Drain(capture.Get(), received, frames, [&](const float* data, size_t n) {
            if (data) for (float x : std::span(data, n))
                peak = std::max(peak, std::isfinite(x) ? std::abs(x) : 1.0f);
        }, error);
        if (packet != Take::Ok) return packet;
        Sleep(4);
    }
    if (peak >= 0.999f) return Take::Clipped;
    return peak > 0 ? Take::Ok : Take::PoorSignal;
}
} // namespace maximus_studio::measurement
