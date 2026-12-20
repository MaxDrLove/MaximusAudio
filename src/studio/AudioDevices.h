#pragma once
// Audio endpoint helpers of the studio (implemented in AudioDevices.cpp): microphone list, default input, Windows
// volume and mute of outputs and inputs, and the shared state of the Output and Input device pages (DevicesPage.cpp).
// Everything here is called on the UI thread; COM must be initialized on the calling thread.
#include "StudioCore.h"

namespace maximus_studio {

// Active microphones (isDefault = console role). As with outputs, COM must be initialized on the calling thread.
std::vector<Endpoint> EnumerateInputs();
// Full MMDevice ID; changes the console, multimedia and communications roles.
HRESULT SetDefaultInput(const std::wstring& endpointId);

struct InputLevel {
    float volume = 0.0f; // Windows master level, scalar 0..1
    bool muted = false;
};

// What a device page currently shows: the device list plus the selected device's level and effect state. The same
// struct backs the output page and the microphone page (input = true). loading is set while the page fills its
// controls from the device, so those programmatic changes are not taken for user input; volumePending marks a
// slider change not yet written to Windows (see DevicesPage.cpp).
struct DevicesState {
    bool input;
    std::vector<Endpoint> devices;
    InputLevel shown;
    bool effectShown = false;
    std::wstring shownId;
    bool loading = false;
    bool volumePending = false;
};
// Creates the page with the output and microphone panels; both states must outlive the window.
HWND CreateDevicesPage(HWND parent, DevicesState& output, DevicesState& input);

// On failure GetInputLevel leaves the last known level untouched.
HRESULT GetInputLevel(const std::wstring& endpointId, InputLevel& level);
HRESULT SetInputVolume(const std::wstring& endpointId, float scalar);
HRESULT SetInputMute(const std::wstring& endpointId, bool muted);

HRESULT GetOutputLevel(const std::wstring& endpointId, InputLevel& level);
HRESULT SetOutputVolume(const std::wstring& endpointId, float scalar);
HRESULT SetOutputMute(const std::wstring& endpointId, bool muted);
}
