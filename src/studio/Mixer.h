// Mixer page: per-application volume control built on the Windows Core Audio session API (WASAPI). The dialog lets
// the user pick a render endpoint, adjust its master volume/mute, watch its peak meter and tweak every audio session
// (one per application) with a volume, mute and left/right trim. Everything runs on the UI thread; COM interfaces are
// kept in MixerState so the page can release them when it is hidden or destroyed.
#pragma once
#include "StudioCore.h"
#include <audioclient.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

namespace maximus_studio {
// One playback session (typically one application) on the selected output, with the control interfaces needed to
// read and change it. `stereo` is optional: sessions that are not stereo do not expose per-channel volume.
struct MixerSession {
    std::wstring id, name;
    Microsoft::WRL::ComPtr<IAudioSessionControl2> control;
    Microsoft::WRL::ComPtr<ISimpleAudioVolume> volume;
    Microsoft::WRL::ComPtr<IChannelAudioVolume> stereo;
};
// State owned by the caller and shared with the dialog procedure through the dialog user data. `selectedSession`
// holds the session instance id so the selection survives a refresh that rebuilds the list.
struct MixerState {
    std::vector<Endpoint> outputs;
    std::vector<MixerSession> sessions;
    std::wstring selectedSession;
    Microsoft::WRL::ComPtr<IAudioMeterInformation> meter;
    Microsoft::WRL::ComPtr<IAudioEndpointVolume> endpoint;
};
// Opens a render endpoint by its id (implemented with the other audio device helpers).
HRESULT OpenMixerOutput(const std::wstring& id, Microsoft::WRL::ComPtr<IMMDevice>& device);
// Creates the modeless mixer dialog as a child of `parent`; `state` must outlive the returned window.
HWND CreateMixerPage(HWND parent, MixerState& state);
}
