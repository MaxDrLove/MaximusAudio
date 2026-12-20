// Implementation of the WASAPI loopback capture declared in LoopbackCapture.h. Layout: format helpers (KindOf,
// ReadSample), the Loopback lifetime functions called from the UI thread, then the capture thread (Run and Capture).
#include "LoopbackCapture.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <system_error>

using Microsoft::WRL::ComPtr;

namespace maximus_studio::audio {
namespace {

// Endpoint id string, used to notice when the default output device changes. Empty on failure.
std::wstring IdOf(IMMDevice* device) {
    LPWSTR raw = nullptr;
    if (FAILED(device->GetId(&raw)) || !raw) return {};
    std::wstring id(raw);
    CoTaskMemFree(raw);
    return id;
}

} // namespace

// Classifies a WAVEFORMATEX. The shared-mode mix format is usually WAVE_FORMAT_EXTENSIBLE, in which case the real
// sample type is in the SubFormat GUID rather than in wFormatTag. Only 32-bit float and 16/24/32-bit integer PCM
// are supported.
SampleKind KindOf(const WAVEFORMATEX& format) {
    WORD tag = format.wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE && format.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto& extensible = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(format);
        // KSDATAFORMAT subtypes: {0000tttt-0000-0010-8000-00aa00389b71}, without depending on ksuser.lib.
        const auto subtype = [](WORD t) { return GUID{t, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}}; };
        if (IsEqualGUID(extensible.SubFormat, subtype(WAVE_FORMAT_IEEE_FLOAT))) tag = WAVE_FORMAT_IEEE_FLOAT;
        else if (IsEqualGUID(extensible.SubFormat, subtype(WAVE_FORMAT_PCM))) tag = WAVE_FORMAT_PCM;
        else return SampleKind::Unknown;
    }
    if (tag == WAVE_FORMAT_IEEE_FLOAT && format.wBitsPerSample == 32) return SampleKind::Float32;
    if (tag != WAVE_FORMAT_PCM) return SampleKind::Unknown;
    switch (format.wBitsPerSample) {
    case 16: return SampleKind::Int16;
    case 24: return SampleKind::Int24;
    case 32: return SampleKind::Int32;
    default: return SampleKind::Unknown;
    }
}

// Decodes one little-endian sample to -1..1. memcpy avoids unaligned reads. A 24-bit sample is placed in the top
// three bytes of an int32 so it shares the 2^31 scale of the 32-bit case.
float ReadSample(const BYTE* p, SampleKind kind) {
    switch (kind) {
    case SampleKind::Float32: { float v; memcpy(&v, p, 4); return std::isfinite(v) ? v : 0.0f; }
    case SampleKind::Int16: { int16_t v; memcpy(&v, p, 2); return v / 32768.0f; }
    case SampleKind::Int24: return static_cast<float>(static_cast<int32_t>((p[0] << 8) | (p[1] << 16) | (p[2] << 24)) / 2147483648.0);
    case SampleKind::Int32: { int32_t v; memcpy(&v, p, 4); return static_cast<float>(v / 2147483648.0); }
    default: return 0.0f;
    }
}

// Called on the UI thread. Waits at most 2 s for the thread, then detaches it: Core is shared, so the thread can
// finish later without touching freed memory.
Loopback::~Loopback() {
    Core& c = *core_;
    c.quit = true;
    c.want = false;
    if (!worker_.joinable()) return;
    SetEvent(c.wake);
    // A driver call stuck in the thread must not hang the application exit.
    if (WaitForSingleObject(worker_.native_handle(), 2000) == WAIT_OBJECT_0) worker_.join();
    else worker_.detach();
}

// Requests capture and lazily creates the thread on first use. If the thread cannot be created the failure is
// reported through failed() instead of throwing into the UI.
void Loopback::Start() {
    Core& c = *core_;
    if (!c.want.exchange(true)) c.failed = false;
    if (!worker_.joinable()) {
        try {
            worker_ = std::thread([core = core_] { Run(core); });
        } catch (const std::system_error&) {
            c.failed = true;
            return;
        }
    }
    SetEvent(c.wake);
}

void Loopback::Stop() {
    core_->want = false;
    if (worker_.joinable()) SetEvent(core_->wake);
}

// Capture thread: COM must be initialised per thread. Outcomes of Capture: S_FALSE means the default output changed
// (reopen at once), any failure is retried every 500 ms, and S_OK means it was asked to stop.
void Loopback::Run(std::shared_ptr<Core> core) {
    Core& c = *core;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (!c.quit) {
        if (!c.want) {
            WaitForSingleObject(c.wake, INFINITE);
            continue;
        }
        const HRESULT hr = Capture(c);
        if (c.want) c.failed = FAILED(hr);
        if (hr == S_FALSE) continue; // default output changed: reopen immediately
        if (c.want && !c.quit) WaitForSingleObject(c.wake, 500);
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

// One capture session on the current default render device. The device is polled for packets about every 10 ms (the
// wait doubles as a stop signal through the wake event). Frames are averaged across channels into the mono ring.
// The default endpoint is re-checked once a second and S_FALSE is returned when it changed.
HRESULT Loopback::Capture(Core& c) {
    const auto stopping = [&c] { return !c.want || c.quit; };
    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
    ComPtr<IMMDevice> device;
    if (SUCCEEDED(hr)) hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    ComPtr<IAudioClient> client;
    if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, &client);
    WAVEFORMATEX* mix = nullptr;
    if (SUCCEEDED(hr)) hr = client->GetMixFormat(&mix);
    if (FAILED(hr)) return hr;
    const std::unique_ptr<WAVEFORMATEX, void (*)(void*)> format(mix, CoTaskMemFree);
    const SampleKind kind = KindOf(*format);
    const UINT channels = format->nChannels;
    const UINT stride = format->nBlockAlign;
    const UINT bytes = format->wBitsPerSample / 8;
    if (kind == SampleKind::Unknown || !channels || stride < channels * bytes) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    // The requested buffer is 1,000,000 units of 100 ns, i.e. 100 ms, in shared mode with the loopback flag.
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1'000'000, 0, format.get(), nullptr);
    ComPtr<IAudioCaptureClient> capture;
    if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&capture));
    if (SUCCEEDED(hr)) hr = client->Start();
    if (FAILED(hr)) return hr;
    {
        std::lock_guard lock(c.mutex);
        c.rate = format->nSamplesPerSec;
    }
    c.failed = false;
    const std::wstring id = IdOf(device.Get());
    ULONGLONG checked = GetTickCount64();
    while (!stopping() && SUCCEEDED(hr)) {
        WaitForSingleObject(c.wake, 10);
        UINT32 packet = 0;
        while (SUCCEEDED(hr = capture->GetNextPacketSize(&packet)) && packet) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) break;
            {
                std::lock_guard lock(c.mutex);
                // Packets flagged silent carry undefined data, so they are written as zeros.
                const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data;
                for (UINT32 f = 0; f < frames; ++f) {
                    float sum = 0.0f;
                    if (!silent) for (UINT ch = 0; ch < channels; ++ch) sum += ReadSample(data + f * stride + ch * bytes, kind);
                    c.ring[c.write] = sum / channels;
                    c.write = (c.write + 1) % kRingSize;
                }
                c.last = GetTickCount64();
            }
            capture->ReleaseBuffer(frames);
        }
        if (SUCCEEDED(hr) && GetTickCount64() - checked >= 1000) {
            checked = GetTickCount64();
            ComPtr<IMMDevice> current;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &current)) && IdOf(current.Get()) != id)
                hr = S_FALSE;
        }
    }
    client->Stop();
    return stopping() ? S_OK : hr;
}

} // namespace maximus_studio::audio
