#pragma once
// Public interface of the Auto EQ acoustic measurement (AutoEqMeasurement.cpp) and of the saved measured-device store
// with its dialogs (AutoEqDevices.cpp). The sampling functions block, so call them from a worker thread; the dialog
// functions (ChooseDevice, ShowTest) are modal and belong on the UI thread.
#include "AutoEq.h"
#include "StudioCore.h"
#include <atomic>
#include <span>

namespace maximus_studio::measurement {

struct Device {
    DWORD rate = 0; // Shared output rate for designing the correction, not the microphone sample rate.
    maximus_autoeq::Curve response;
};

// Why a measurement take ended. Ok is the only success; the rest map to a user message
// (clipping, no pilot found, too few clean bands, cancelled, driver error, or lost audio data).
enum class Take { Ok, NoReference, Clipped, PoorSignal, Cancelled, AudioError, Discontinuity };
// Which dialog mode: output tone only, microphone level only, or the full response measurement.
enum class Test { Output, Microphone, Response };

// Both shared streams request mono capture / stereo render at 48 kHz; the band limit also respects both native rates.
// Stimulus timing in frames at kRate (48 kHz): lead-in silence 0.5 s, 1 kHz pilot 0.4 s, gap 0.25 s, then kStep
// (0.45 s) per band. See AutoEqMeasurement.cpp for the full layout.
inline constexpr int kRate = 48000, kLead = 24000, kMarker = 19200, kGap = 12000, kStep = 21600;
std::vector<double> Bands(DWORD outputRate, DWORD inputRate);
float Stimulus(size_t frame, std::span<const double> bands);
Take Analyze(std::span<const float> recording, std::span<const double> bands, maximus_autoeq::Curve& response);
Take Sample(const std::wstring& output, const std::wstring& input, const std::atomic_bool& cancel,
            std::atomic_int& percent, Device& device, HRESULT& error);
Take TestOutput(const std::wstring& output, const std::atomic_bool& cancel, HRESULT& error);
Take TestMicrophone(const std::wstring& input, const std::atomic_bool& cancel, float& peak, HRESULT& error);

LSTATUS ListDevices(std::vector<std::wstring>& names);
LSTATUS CreateDevice(const std::wstring& name, const Device& device);
LSTATUS ReadDevice(const std::wstring& name, Device& device);
bool ChooseDevice(HWND owner, const maximus_autoeq::Curve& loaded, DWORD designRate, Device& device, std::wstring& name);
bool ShowTest(HWND owner, Test test, Device& device);

} // namespace maximus_studio::measurement
