// System-audio capture for the visualizers (spectrum, equalizer view, karaoke): WASAPI loopback of the default output,
// reduced to a mono ring buffer. The capture thread is owned by Loopback; consumers on the UI thread only call
// Snapshot, which takes a short mutex. Also exposes the sample-format helpers shared with other capture code.
#pragma once
#include "StudioCore.h"

#include <mmreg.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

namespace maximus_studio::audio {

// A fixed-size array of samples, used as the unit of data exchanged between the capture ring and the FFT code.
template<size_t N> using Block = std::array<float, N>;

// Sample format of a shared mix format; Unknown: not supported (the capture fails).
enum class SampleKind { Unknown, Float32, Int16, Int24, Int32 };
SampleKind KindOf(const WAVEFORMATEX& format);
// Sample at p, scaled to -1..1; a non-finite float (NaN, infinity) gives 0.
float ReadSample(const BYTE* p, SampleKind kind);

// WASAPI loopback of the default output. A dedicated thread mixes the channels down to mono into a ring; the UI thread
// copies the latest samples (Snapshot). It follows default-output changes (checked every second) and retries every
// 500 ms after a failure. Start and Stop only flip a flag and wake the thread, which opens or releases the device on
// its own time: the UI thread never waits for the audio engine (a driver call can take seconds).
class Loopback {
public:
    static constexpr size_t kRingSize = 8192; // latest samples kept: the longest FFT (equalizer)

    Loopback() : core_(std::make_shared<Core>()) {}
    Loopback(const Loopback&) = delete;
    Loopback& operator=(const Loopback&) = delete;
    ~Loopback();

    void Start();
    void Stop();
    bool wanted() const { return core_->want; }
    bool failed() const { return core_->failed; }
    // The ring is circular and `write` is the next slot to fill (so also the oldest sample): reading N samples from
    // write - N, modulo the ring size, gives the newest N in order. Copied under the mutex, then free to use.
    // Silence means no packet in the last 250 ms (loopback delivers nothing while no application plays).
    // Latest N mono samples, oldest first; false without recent sound (silence).
    template<size_t N> bool Snapshot(Block<N>& out, DWORD& rate) {
        static_assert(N <= kRingSize);
        Core& c = *core_;
        std::lock_guard lock(c.mutex);
        rate = c.rate;
        const size_t start = c.write + kRingSize - N;
        for (size_t i = 0; i < N; ++i) out[i] = c.ring[(start + i) % kRingSize];
        return GetTickCount64() - c.last < 250;
    }

private:
    // State shared between the UI thread and the capture thread. `want` is the requested state, `failed` reports the
    // last open or capture error to the UI, `wake` interrupts the thread's waits; `mutex` guards the ring, the
    // write index (next slot to fill), the sample rate of the current device and the tick count of the last packet.
    // Shared with the thread so that it can outlive a Loopback whose destructor gave up waiting for a stuck driver.
    struct Core {
        Core() : wake(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
        ~Core() { if (wake) CloseHandle(wake); }
        std::atomic<bool> want{false}, quit{false}, failed{false};
        HANDLE wake;
        std::mutex mutex;
        Block<kRingSize> ring{};
        size_t write = 0;
        DWORD rate = 48000;
        ULONGLONG last = 0;
    };

    // Thread body: waits for `want`, runs Capture, and retries until `quit`. Capture does one device session.
    static void Run(std::shared_ptr<Core> core);
    static HRESULT Capture(Core& c);

    std::shared_ptr<Core> core_;
    std::thread worker_;
};

} // namespace maximus_studio::audio
