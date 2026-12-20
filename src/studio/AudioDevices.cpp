// Windows audio endpoint access for the studio (Core Audio / MMDevice plus a little registry and PnP):
// enumerates active outputs and microphones, tells whether the Maximus effect is declared on each one, reads
// and sets default devices and master volume/mute, probes the best exclusive-mode format, lists the spatial
// formats Windows offers, and posts a message to the studio when the device list changes.
// All functions need COM initialized on the calling thread. The endpoint change notifications arrive on a
// Windows-owned thread, so the notifier only posts a message and the UI thread does the real work.
#include "AudioDevices.h"

#include "MaximusSettings.h"

#include <initguid.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <ks.h>
#include <ksmedia.h>
#include <cfgmgr32.h>
#include <filesystem>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>
#include "Mixer.h"

#include <atomic>

using Microsoft::WRL::ComPtr;

namespace maximus_studio {
namespace {

// Undocumented interface of the Windows Sound panel: only SetDefaultEndpoint (11th method) is used.
MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8")
IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR deviceId, ERole role) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

// Class id of the PolicyConfig client that implements the interface above.
constexpr CLSID kPolicyConfigClient = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
// Per-endpoint registry roots under HKLM, completed with the endpoint GUID (the FxProperties subkey lists its effects).
constexpr wchar_t kRenderKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Render\\";
constexpr wchar_t kCaptureKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Capture\\";

// Spatial encoder descriptors (Settings > Sound list): VT_BLOB of 0x336 bytes each (WCHAR name, format GUID at +0x300).
constexpr PROPERTYKEY kSpatialEncoderDescriptors = {
    {0xa45429a4, 0xaa63, 0x4480, {0xb7, 0xf8, 0x3f, 0x25, 0x52, 0xda, 0xee, 0x93}}, 2};
constexpr ULONG kEncoderDescriptorSize = 0x336;
constexpr ULONG kEncoderDescriptorFormatOffset = 0x300;

// PROPERTYKEY has no operator==, so compare the GUID and the property id by hand.
bool SameKey(const PROPERTYKEY& a, const PROPERTYKEY& b) {
    return a.pid == b.pid && IsEqualGUID(a.fmtid, b.fmtid);
}

// True when any string value under the endpoint FxProperties key mentions the Maximus APO CLSID. Windows stores the
// effect list in several values whose names vary by driver, so every REG_SZ / REG_MULTI_SZ value is scanned.
bool HasMaximusEffect(EDataFlow flow, const std::wstring& endpointGuid) {
    const std::wstring path = (flow == eCapture ? kCaptureKey : kRenderKey) + endpointGuid + L"\\FxProperties";
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return false;
    }
    const std::wstring clsid = ToLower(maximus_settings::kApoClsid);
    std::vector<wchar_t> name(512);
    std::vector<BYTE> data(8192);
    bool found = false;
    for (DWORD index = 0; !found; ++index) {
        DWORD nameLength = static_cast<DWORD>(name.size());
        DWORD dataSize = static_cast<DWORD>(data.size());
        DWORD type = 0;
        const LSTATUS status =
            RegEnumValueW(key, index, name.data(), &nameLength, nullptr, &type, data.data(), &dataSize);
        if (status == ERROR_MORE_DATA) continue;
        if (status != ERROR_SUCCESS) break;
        if (type != REG_SZ && type != REG_MULTI_SZ) continue;
        std::wstring text(reinterpret_cast<const wchar_t*>(data.data()), dataSize / sizeof(wchar_t));
        found = ToLower(text).find(clsid) != std::wstring::npos;
    }
    RegCloseKey(key);
    return found;
}

// True when the APO COM class is registered and its InprocServer32 really points at MaximusAPO.dll
// (a stale or foreign registration must not make the endpoints look installed).
bool MaximusRegistered() {
    const auto key = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + maximus_settings::kApoClsid + L"\\InprocServer32";
    wchar_t file[32768];
    DWORD bytes = sizeof(file);
    return RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), nullptr, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
                        nullptr, file, &bytes) == ERROR_SUCCESS &&
           _wcsicmp(std::filesystem::path(file).filename().c_str(), L"MaximusAPO.dll") == 0;
}

// PnP instance id of the device behind the endpoint, only when that devnode is currently present
// (checked through Configuration Manager); empty for a disconnected or unknown device.
std::wstring PresentInstance(IPropertyStore* store, const std::wstring& endpointId) {
    std::wstring id;
    PROPVARIANT value{};
    if (store && SUCCEEDED(store->GetValue(PKEY_Device_InstanceId, &value)) && value.vt == VT_LPWSTR && value.pwszVal)
        id = value.pwszVal;
    PropVariantClear(&value);
    DEVINST node;
    if (!id.empty() && CM_Locate_DevNodeW(&node, id.data(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) return id;
    // Some drivers only provide the AudioEndpoint devnode enumerated by SWD.
    id = L"SWD\\MMDEVAPI\\" + endpointId;
    return CM_Locate_DevNodeW(&node, id.data(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS ? id : L"";
}

ComPtr<IMMDeviceEnumerator> CreateEnumerator() {
    ComPtr<IMMDeviceEnumerator> enumerator;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
    return enumerator;
}

std::wstring DeviceId(IMMDevice* device) {
    std::wstring result;
    LPWSTR id = nullptr;
    if (device && SUCCEEDED(device->GetId(&id)) && id) {
        result = id;
        CoTaskMemFree(id);
    }
    return result;
}

// Core Audio callback object. Its methods run on a Windows thread, never on the UI thread, so they must not touch
// the UI: every relevant change just posts one message (no payload) and the UI thread re-enumerates the devices.
// Reference counted by hand because it is deleted when Windows and this file both drop their references.
class EndpointNotifier final : public IMMNotificationClient {
public:
    EndpointNotifier(HWND target, UINT message) : target_(target), message_(message) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = --refs_;
        if (refs == 0) delete this;
        return refs;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
            *object = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return Post(); }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return Post(); }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return Post(); }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        return (flow == eRender || flow == eCapture) && role == eConsole ? Post() : S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY key) override {
        return SameKey(key, PKEY_Device_FriendlyName) || SameKey(key, PKEY_AudioEndpoint_Disable_SysFx) ? Post() : S_OK;
    }

private:
    HRESULT Post() {
        PostMessageW(target_, message_, 0, 0);
        return S_OK;
    }

    std::atomic<ULONG> refs_{1};
    HWND target_;
    UINT message_;
};

// The single active notification registration (see StartEndpointNotifications / StopEndpointNotifications).
ComPtr<IMMDeviceEnumerator> g_notifyEnumerator;
EndpointNotifier* g_notifier = nullptr;

// Builds the Endpoint list for active devices of one direction (eRender = outputs, eCapture = microphones).
// Devices without a usable id are skipped; the friendly name falls back to the GUID.
std::vector<Endpoint> EnumerateActive(EDataFlow flow) {
    std::vector<Endpoint> endpoints;
    ComPtr<IMMDeviceEnumerator> enumerator = CreateEnumerator();
    if (!enumerator) return endpoints;

    std::wstring defaultId;
    ComPtr<IMMDevice> defaultDevice;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &defaultDevice))) {
        defaultId = DeviceId(defaultDevice.Get());
    }

    ComPtr<IMMDeviceCollection> collection;
    UINT count = 0;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &collection)) ||
        FAILED(collection->GetCount(&count))) {
        return endpoints;
    }
    const bool registered = MaximusRegistered();
    for (UINT index = 0; index < count; ++index) {
        ComPtr<IMMDevice> device;
        if (FAILED(collection->Item(index, &device))) continue;
        Endpoint endpoint;
        endpoint.id = DeviceId(device.Get());
        endpoint.guid = NormalizeGuid(endpoint.id);
        if (endpoint.id.empty() || endpoint.guid.empty()) continue;
        endpoint.isDefault = _wcsicmp(endpoint.id.c_str(), defaultId.c_str()) == 0;

        ComPtr<IPropertyStore> store;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store))) {
            PROPVARIANT value;
            PropVariantInit(&value);
            if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
                endpoint.name = value.pwszVal;
            }
            PropVariantClear(&value);
            if (SUCCEEDED(store->GetValue(PKEY_AudioEndpoint_Disable_SysFx, &value)) && value.vt == VT_UI4) {
                endpoint.sysFxDisabled = value.ulVal == ENDPOINT_SYSFX_DISABLED;
            } else {
                // The property store did not expose the flag: read the same Windows value straight from the registry.
                const auto path = (flow == eCapture ? kCaptureKey : kRenderKey) + endpoint.guid + L"\\FxProperties";
                DWORD disabled = 0, bytes = sizeof(disabled);
                if (RegGetValueW(HKEY_LOCAL_MACHINE, path.c_str(), L"{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5",
                                 RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &disabled, &bytes) == ERROR_SUCCESS)
                    endpoint.sysFxDisabled = disabled == ENDPOINT_SYSFX_DISABLED;
            }
            PropVariantClear(&value);
        }
        if (endpoint.name.empty()) endpoint.name = endpoint.guid;
        endpoint.instanceId = PresentInstance(store.Get(), endpoint.id);
        endpoint.maximusInstalled = registered && HasMaximusEffect(flow, endpoint.guid);
        endpoint.pack = QueryEffectPack(endpoint.id, flow == eCapture);
        endpoints.push_back(std::move(endpoint));
    }
    return endpoints;
}

// Opens an endpoint by full MMDevice id. With a flow other than eAll, an id of the opposite direction
// (a microphone passed as an output, or the reverse) is rejected with E_INVALIDARG.
HRESULT OpenEndpoint(const std::wstring& id, EDataFlow expectedFlow, ComPtr<IMMDevice>& device) {
    if (id.empty()) return E_INVALIDARG;
    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) return hr;
    hr = enumerator->GetDevice(id.c_str(), &device);
    if (FAILED(hr) || expectedFlow == eAll) return hr;
    ComPtr<IMMEndpoint> endpoint;
    hr = device.As(&endpoint);
    if (FAILED(hr)) return hr;
    EDataFlow flow{};
    hr = endpoint->GetDataFlow(&flow);
    if (FAILED(hr)) return hr;
    return flow == expectedFlow ? S_OK : E_INVALIDARG;
}

HRESULT OpenVolume(const std::wstring& id, EDataFlow flow, ComPtr<IAudioEndpointVolume>& volume) {
    ComPtr<IMMDevice> device;
    const HRESULT hr = OpenEndpoint(id, flow, device);
    return FAILED(hr) ? hr : device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_INPROC_SERVER, nullptr,
                                              reinterpret_cast<void**>(volume.GetAddressOf()));
}

// Reads the endpoint shared-mode format (the PKEY_AudioEngine_DeviceFormat blob) and normalizes it to
// WAVEFORMATEXTENSIBLE. Only PCM and float are accepted; anything inconsistent gives ERROR_INVALID_DATA.
HRESULT ReadDeviceFormat(IMMDevice* device, WAVEFORMATEXTENSIBLE& wave) {
    ComPtr<IPropertyStore> store;
    HRESULT hr = device->OpenPropertyStore(STGM_READ, &store);
    PROPVARIANT value{};
    if (SUCCEEDED(hr)) hr = store->GetValue(PKEY_AudioEngine_DeviceFormat, &value);
    if (SUCCEEDED(hr)) {
        hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        if (value.vt == VT_BLOB && value.blob.pBlobData && value.blob.cbSize >= sizeof(PCMWAVEFORMAT)) {
            std::memcpy(&wave, value.blob.pBlobData, (std::min)(sizeof(wave), static_cast<size_t>(value.blob.cbSize)));
            auto& w = wave.Format;
            if (w.wFormatTag == WAVE_FORMAT_PCM || w.wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
                wave.SubFormat = w.wFormatTag == WAVE_FORMAT_PCM ? KSDATAFORMAT_SUBTYPE_PCM : KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
                wave.Samples.wValidBitsPerSample = w.wBitsPerSample;
                wave.dwChannelMask = w.nChannels == 1 ? KSAUDIO_SPEAKER_MONO : w.nChannels == 2 ? KSAUDIO_SPEAKER_STEREO : 0;
                hr = S_OK;
            } else if (w.wFormatTag == WAVE_FORMAT_EXTENSIBLE && value.blob.cbSize >= sizeof(wave) &&
                       w.cbSize >= sizeof(wave) - sizeof(w) &&
                       (wave.SubFormat == KSDATAFORMAT_SUBTYPE_PCM || wave.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))
                hr = S_OK;
            if (!w.nChannels || w.nChannels > 32 || !w.nSamplesPerSec || !wave.Samples.wValidBitsPerSample ||
                wave.Samples.wValidBitsPerSample > w.wBitsPerSample) hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
    }
    PropVariantClear(&value);
    return hr;
}

// Asks the driver whether exclusive mode accepts this rate, valid bit depth and container size (bits per sample
// actually stored, for example 24 valid bits in a 32-bit container). The channel layout of the shared format is kept.
// Only IsFormatSupported is called: no stream is opened and nothing is played.
HRESULT ProbeFormat(IAudioClient* client, WAVEFORMATEXTENSIBLE wave, DWORD rate, WORD bits, WORD container) {
    auto& w = wave.Format;
    w.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    w.cbSize = sizeof(wave) - sizeof(w);
    w.nSamplesPerSec = rate;
    w.wBitsPerSample = container;
    w.nBlockAlign = static_cast<WORD>(w.nChannels * (container / 8));
    w.nAvgBytesPerSec = rate * w.nBlockAlign;
    wave.Samples.wValidBitsPerSample = bits;
    auto hr = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w, nullptr);
    // Some mono/stereo drivers only accept the same layout as plain WAVEFORMATEX.
    if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT && bits == container &&
        ((w.nChannels == 1 && (!wave.dwChannelMask || wave.dwChannelMask == KSAUDIO_SPEAKER_MONO)) ||
         (w.nChannels == 2 && (!wave.dwChannelMask || wave.dwChannelMask == KSAUDIO_SPEAKER_STEREO)))) {
        w.wFormatTag = wave.SubFormat == KSDATAFORMAT_SUBTYPE_PCM ? WAVE_FORMAT_PCM : WAVE_FORMAT_IEEE_FLOAT;
        w.cbSize = 0;
        hr = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w, nullptr);
    }
    return hr;
}
}

// Reports the shared format of an output and the best exclusive-mode format the driver confirms
// (see RankFormats). On failure result.probe holds the HRESULT and only the part already known is filled.
AudioQuality InspectQuality(const std::wstring& id) {
    AudioQuality result;
    ComPtr<IMMDevice> device;
    WAVEFORMATEXTENSIBLE wave{};
    result.probe = OpenEndpoint(id, eAll, device);
    if (SUCCEEDED(result.probe)) result.probe = ReadDeviceFormat(device.Get(), wave);
    if (FAILED(result.probe)) return result;
    result.shared = result.best = {wave.Format.nSamplesPerSec, wave.Samples.wValidBitsPerSample, wave.Format.nChannels,
                                    wave.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT};
    ComPtr<IAudioClient> client;
    result.probe = device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                                    reinterpret_cast<void**>(client.GetAddressOf()));
    if (FAILED(result.probe)) return result;
    return RankFormats(result.shared, [&](DWORD rate, WORD bits, WORD container) {
        return ProbeFormat(client.Get(), wave, rate, bits, container);
    });
}

// Searches for the best format that is not lower than the shared one. Candidates are tried from the highest bit
// depth down and, for each depth, from the highest rate down; the first one the probe accepts wins.
// The rate list ends with the shared rate so that a higher bit depth alone can still be found. A float shared
// format only keeps its own depth. A 20 or 24-bit depth may sit in a larger container (24 or 32 bits), other
// depths only in a container of exactly their size. A probe error other than unsupported stops the search
// and is returned in probe.
AudioQuality RankFormats(AudioResolution shared, const std::function<HRESULT(DWORD, WORD, WORD)>& probe) {
    AudioQuality result{shared, shared, AUDCLNT_E_UNSUPPORTED_FORMAT};
    const DWORD rates[] = {768000, 705600, 384000, 352800, 192000, 176400, 96000, 88200, 64000, 48000,
                           44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, result.shared.hz};
    constexpr WORD depths[] = {32, 24, 20, 16, 8}, containers[] = {8, 16, 24, 32};
    for (WORD bits : depths) {
        if (bits < result.shared.bits || (result.shared.floating && bits != result.shared.bits)) continue;
        for (const DWORD rate : rates) {
            if (rate < shared.hz) continue;
            for (WORD container : containers) {
                if (container < bits || (container != bits && bits != 20 && bits != 24)) continue;
                const HRESULT hr = probe(rate, bits, container);
                if (hr == S_OK) {
                    result.best.bits = bits;
                    result.best.hz = rate;
                    result.probe = S_OK;
                    return result;
                }
                if (hr != AUDCLNT_E_UNSUPPORTED_FORMAT && hr != S_FALSE) { result.probe = hr; return result; }
            }
        }
    }
    return result;
}

// One user-facing sentence about the shared format and the highest tested exclusive-mode format.
std::wstring QualityText(const AudioQuality& q) {
    const auto resolution = [](const AudioResolution& r) {
        const std::wstring channels =
            r.channels == 1 ? std::wstring(Tr(L"1 channel")) : TrFormat(L"%u channels", static_cast<unsigned>(r.channels));
        return r.floating
                   ? TrFormat(L"%u-bit float, %lu Hz, %ls", static_cast<unsigned>(r.bits), static_cast<unsigned long>(r.hz), channels.c_str())
                   : TrFormat(L"%u-bit PCM, %lu Hz, %ls", static_cast<unsigned>(r.bits), static_cast<unsigned long>(r.hz), channels.c_str());
    };
    const std::wstring result =
        q.probe != S_OK ? TrFormat(L"Capabilities not confirmed (0x%08lX).", static_cast<unsigned long>(q.probe)) :
        q.higher() ? TrFormat(L"Highest tested in exclusive mode: %ls.", resolution(q.best).c_str()) :
                     std::wstring(Tr(L"No higher format confirmed among those tested."));
    return q.shared.hz ? TrFormat(L"Shared format: %ls. %ls", resolution(q.shared).c_str(), result.c_str()) : result;
}

// Used by the mixer (Mixer.h): opens a render endpoint, refusing a capture id.
HRESULT OpenMixerOutput(const std::wstring& id, ComPtr<IMMDevice>& device) {
    return OpenEndpoint(id, eRender, device);
}

std::vector<Endpoint> EnumerateEndpoints() { return EnumerateActive(eRender); }
std::vector<Endpoint> EnumerateInputs() { return EnumerateActive(eCapture); }

const Endpoint* FindDefaultEndpoint(const std::vector<Endpoint>& endpoints) {
    for (const Endpoint& endpoint : endpoints) {
        if (endpoint.isDefault) return &endpoint;
    }
    return nullptr;
}

// Matching order, most to least strict: full id or GUID, exact name, then a name containing the query.
// The first hit of the strictest level wins, so a partial name never shadows an exact one.
const Endpoint* FindEndpoint(const std::vector<Endpoint>& endpoints, std::wstring_view query) {
    const std::wstring wanted(query);
    const std::wstring guid = NormalizeGuid(query);
    for (const Endpoint& endpoint : endpoints) {
        if (_wcsicmp(endpoint.id.c_str(), wanted.c_str()) == 0 || (!guid.empty() && endpoint.guid == guid)) {
            return &endpoint;
        }
    }
    for (const Endpoint& endpoint : endpoints) {
        if (_wcsicmp(endpoint.name.c_str(), wanted.c_str()) == 0) return &endpoint;
    }
    for (const Endpoint& endpoint : endpoints) {
        if (!wanted.empty() && ContainsNoCase(endpoint.name, wanted)) return &endpoint;
    }
    return nullptr;
}

// Windows has no public API to change the default device, so the undocumented PolicyConfig interface is used.
// It is refused for the packaged (MSIX) build. All three roles are set so that apps using the multimedia or
// communications default follow the console default.
static HRESULT SetDefaultRoles(const std::wstring& endpointId) {
    if (RunningPackaged()) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    ComPtr<IPolicyConfig> policy;
    HRESULT hr = CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&policy));
    for (ERole role : {eConsole, eMultimedia, eCommunications}) {
        if (SUCCEEDED(hr)) hr = policy->SetDefaultEndpoint(endpointId.c_str(), role);
    }
    return hr;
}

HRESULT SetDefaultOutput(const std::wstring& endpointId) { return SetDefaultRoles(endpointId); }

// Checks that the id really is a capture endpoint first, so an output id can never be made the default input.
HRESULT SetDefaultInput(const std::wstring& endpointId) {
    ComPtr<IMMDevice> device;
    const HRESULT hr = OpenEndpoint(endpointId, eCapture, device);
    return FAILED(hr) ? hr : SetDefaultRoles(endpointId);
}

// Windows master volume (scalar 0..1) and mute of an endpoint; the public Input/Output wrappers follow below.
namespace {
HRESULT GetLevel(const std::wstring& endpointId, EDataFlow flow, InputLevel& level) {
    ComPtr<IAudioEndpointVolume> volume;
    HRESULT hr = OpenVolume(endpointId, flow, volume);
    float scalar = 0.0f;
    BOOL muted = FALSE;
    if (SUCCEEDED(hr)) hr = volume->GetMasterVolumeLevelScalar(&scalar);
    if (SUCCEEDED(hr)) hr = volume->GetMute(&muted);
    if (SUCCEEDED(hr)) level = {scalar, muted != FALSE};
    return hr;
}

HRESULT SetVolume(const std::wstring& endpointId, EDataFlow flow, float scalar) {
    if (!(scalar >= 0.0f && scalar <= 1.0f)) return E_INVALIDARG;
    ComPtr<IAudioEndpointVolume> volume;
    const HRESULT hr = OpenVolume(endpointId, flow, volume);
    return FAILED(hr) ? hr : volume->SetMasterVolumeLevelScalar(scalar, nullptr);
}

HRESULT SetMute(const std::wstring& endpointId, EDataFlow flow, bool muted) {
    ComPtr<IAudioEndpointVolume> volume;
    const HRESULT hr = OpenVolume(endpointId, flow, volume);
    return FAILED(hr) ? hr : volume->SetMute(muted, nullptr);
}
}

HRESULT GetInputLevel(const std::wstring& id, InputLevel& level) { return GetLevel(id, eCapture, level); }
HRESULT SetInputVolume(const std::wstring& id, float scalar) { return SetVolume(id, eCapture, scalar); }
HRESULT SetInputMute(const std::wstring& id, bool muted) { return SetMute(id, eCapture, muted); }
HRESULT GetOutputLevel(const std::wstring& id, InputLevel& level) { return GetLevel(id, eRender, level); }
HRESULT SetOutputVolume(const std::wstring& id, float scalar) { return SetVolume(id, eRender, scalar); }
HRESULT SetOutputMute(const std::wstring& id, bool muted) { return SetMute(id, eRender, muted); }

// Parses the undocumented spatial encoder blob of the endpoint (layout described at kSpatialEncoderDescriptors):
// a size that is not a whole number of descriptors means the format is unknown, so the result is rejected.
bool ReadOfferedSpatialFormats(const std::wstring& endpointId, std::vector<std::wstring>& formats) {
    formats.clear();
    ComPtr<IMMDeviceEnumerator> enumerator = CreateEnumerator();
    ComPtr<IMMDevice> device;
    ComPtr<IPropertyStore> store;
    if (!enumerator || FAILED(enumerator->GetDevice(endpointId.c_str(), &device)) ||
        FAILED(device->OpenPropertyStore(STGM_READ, &store))) {
        return false;
    }
    PROPVARIANT value;
    PropVariantInit(&value);
    const bool valid = SUCCEEDED(store->GetValue(kSpatialEncoderDescriptors, &value)) && value.vt == VT_BLOB &&
                       value.blob.pBlobData && value.blob.cbSize % kEncoderDescriptorSize == 0;
    if (valid) {
        for (ULONG offset = 0; offset < value.blob.cbSize; offset += kEncoderDescriptorSize) {
            GUID format{};
            memcpy(&format, value.blob.pBlobData + offset + kEncoderDescriptorFormatOffset, sizeof(format));
            wchar_t text[39] = {};
            if (StringFromGUID2(format, text, ARRAYSIZE(text))) formats.push_back(ToLower(text));
        }
    }
    PropVariantClear(&value);
    return valid;
}

// Registers a single notifier (replacing any previous one) that posts `message` to `target` on device changes.
bool StartEndpointNotifications(HWND target, UINT message) {
    StopEndpointNotifications();
    g_notifyEnumerator = CreateEnumerator();
    if (!g_notifyEnumerator) return false;
    g_notifier = new EndpointNotifier(target, message);
    if (FAILED(g_notifyEnumerator->RegisterEndpointNotificationCallback(g_notifier))) {
        g_notifier->Release();
        g_notifier = nullptr;
        g_notifyEnumerator.Reset();
        return false;
    }
    return true;
}

void StopEndpointNotifications() {
    if (g_notifyEnumerator && g_notifier) g_notifyEnumerator->UnregisterEndpointNotificationCallback(g_notifier);
    if (g_notifier) {
        g_notifier->Release();
        g_notifier = nullptr;
    }
    g_notifyEnumerator.Reset();
}
}
