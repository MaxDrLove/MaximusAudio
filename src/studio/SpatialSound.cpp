// Windows spatial audio formats (Sonic, Dolby Atmos, DTS) and the Maximus effects pack, read and changed through
// WinRT (Windows.Media.Audio). Used by the Spatial page and the command line. WinRT calls here are thread agnostic;
// BeginSetSpatialFormat reports back on an arbitrary thread, the Blocking variant is meant for an MTA thread.
#include "StudioCore.h"
#include "EffectPack.h"

#include <appmodel.h>
#include <unknwn.h>
#include <winrt/base.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.ApplicationModel.Activation.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Audio.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>

namespace maximus_studio {
namespace {

using winrt::Windows::Foundation::AsyncStatus;
using winrt::Windows::Foundation::IAsyncOperation;
using winrt::Windows::Media::Audio::SetDefaultSpatialAudioFormatResult;
using winrt::Windows::Media::Audio::SpatialAudioDeviceConfiguration;
using winrt::Windows::Media::Audio::SpatialAudioFormatSubtype;

// Interface path expected by GetForDeviceId (same as MediaDevice::GetDefaultAudioRenderId).
// The suffix is the MMDevice interface class GUID: the first is the capture class, the second the render class.
std::wstring InterfacePath(const std::wstring& endpointId, bool capture) {
    return L"\\\\?\\SWD#MMDEVAPI#" + endpointId +
        (capture ? L"#{2eef81be-33fa-4800-9670-1cd474972c3f}" : L"#{e6327cad-dcec-4949-ae8a-991e976a79d2}");
}
SpatialAudioDeviceConfiguration Open(const std::wstring& endpointId) {
    return SpatialAudioDeviceConfiguration::GetForDeviceId(InterfacePath(endpointId, false));
}

// Single subscription to ConfigurationChanged; kept alive here so the revoker can unsubscribe in StopSpatialWatch.
SpatialAudioDeviceConfiguration g_watchConfig{nullptr};
SpatialAudioDeviceConfiguration::ConfigurationChanged_revoker g_watchRevoker;

// Formats Studio knows how to name: key = stable id stored in settings, label = English text (translated later),
// subtype = lazy lookup of the Windows GUID (a lambda because some formats do not exist on older Windows builds).
struct KnownFormat {
    const wchar_t* key;
    const wchar_t* label;
    winrt::hstring (*subtype)();
};

constexpr KnownFormat kKnownFormats[] = {
    {L"sonic", TrNoop(L"Windows Sonic for Headphones"), [] { return SpatialAudioFormatSubtype::WindowsSonic(); }},
    {L"atmos-headphones", TrNoop(L"Dolby Atmos for Headphones"),
     [] { return SpatialAudioFormatSubtype::DolbyAtmosForHeadphones(); }},
    {L"atmos-hometheater", TrNoop(L"Dolby Atmos for home theater"),
     [] { return SpatialAudioFormatSubtype::DolbyAtmosForHomeTheater(); }},
    {L"atmos-speakers", TrNoop(L"Dolby Atmos for speakers"),
     [] { return SpatialAudioFormatSubtype::DolbyAtmosForSpeakers(); }},
    {L"dts-headphonex", L"DTS Headphone:X", [] { return SpatialAudioFormatSubtype::DTSHeadphoneX(); }},
    {L"dts-x-ultra", L"DTS:X Ultra", [] { return SpatialAudioFormatSubtype::DTSXUltra(); }},
    {L"dts-x-hometheater", TrNoop(L"DTS:X for home theater"),
     [] { return SpatialAudioFormatSubtype::DTSXForHomeTheater(); }},
};

// English list resolved once; formats whose subtype getter throws (missing in this Windows version) are dropped.
const std::vector<SpatialFormat>& EnglishFormats() {
    static const std::vector<SpatialFormat> formats = [] {
        std::vector<SpatialFormat> list;
        for (const KnownFormat& known : kKnownFormats) {
            try {
                std::wstring subtype = NormalizeGuid(known.subtype());
                if (!subtype.empty()) list.push_back({known.key, known.label, std::move(subtype)});
            } catch (...) {
                // Format missing from this version of Windows.
            }
        }
        return list;
    }();
    return formats;
}
}

// Asks Windows whether the Maximus effects pack is selected for this endpoint (capture or render side).
PackInfo QueryEffectPack(const std::wstring& endpointId, bool capture) {
    using namespace winrt::Windows::Media::Audio;
    try {
        const auto pack = AudioEffectsPackConfiguration::GetForDeviceId(
            capture ? maximus_pack::captureId : maximus_pack::renderId, InterfacePath(endpointId, capture));
        if (!pack) return {PackState::Unavailable, E_UNEXPECTED};
        switch (pack.Status()) {
        case AudioEffectsPackStatus::Enabled: return {PackState::Selected, S_OK};
        case AudioEffectsPackStatus::NotEnabled: return {PackState::NotSelected, S_OK};
        case AudioEffectsPackStatus::NotSupported: return {PackState::Unsupported, S_OK};
        default: return {PackState::Unavailable, E_UNEXPECTED};
        }
    } catch (const winrt::hresult_error& e) {
        return {PackState::Unavailable, e.code()};
    }
}

std::wstring PackDescription(const PackInfo& pack) {
    switch (pack.state) {
    case PackState::Selected: return Tr(L"selected by Windows");
    case PackState::NotSelected: return Tr(L"available, not selected");
    case PackState::Unsupported: return Tr(L"not offered on this device");
    default: return TrFormat(L"status unavailable (0x%08lX)", static_cast<unsigned long>(pack.error));
    }
}

// One list per language, translated once so the `label` pointers stay valid.
const std::vector<SpatialFormat>& KnownSpatialFormats() {
    const std::wstring_view language = CurrentUiLanguage();
    if (language == L"en") return EnglishFormats();
    static std::mutex lock;
    static std::map<std::wstring, std::vector<SpatialFormat>, std::less<>> translated;
    const std::lock_guard guard(lock);
    auto found = translated.find(language);
    if (found == translated.end()) {
        std::vector<SpatialFormat> list = EnglishFormats();
        for (SpatialFormat& format : list) format.label = Tr(format.label);
        found = translated.emplace(std::wstring(language), std::move(list)).first;
    }
    return found->second;
}

// Lookup by stored key or by GUID; returns null for unknown formats (for example one Windows adds later).
const SpatialFormat* FindKnownFormat(std::wstring_view keyOrSubtype) {
    const std::wstring key = ToLower(keyOrSubtype);
    for (const SpatialFormat& format : KnownSpatialFormats()) {
        if (key == format.key || SameGuid(keyOrSubtype, format.subtype)) return &format;
    }
    return nullptr;
}

std::wstring SpatialFormatLabel(std::wstring_view subtype) {
    if (IsNullGuid(subtype)) return Tr(L"Off");
    if (const SpatialFormat* format = FindKnownFormat(subtype)) return format->label;
    return TrFormat(L"Format %ls", NormalizeGuid(subtype).c_str());
}

// Reads the current and offered spatial formats of an output; on any WinRT failure everything stays unavailable.
SpatialInfo QuerySpatial(const std::wstring& endpointId) {
    SpatialInfo info;
    if (endpointId.empty()) return info;
    try {
        SpatialAudioDeviceConfiguration config = Open(endpointId);
        info.supported = config.IsSpatialAudioSupported();
        const std::wstring defaultFormat = NormalizeGuid(config.DefaultSpatialAudioFormat());
        const std::wstring activeFormat = NormalizeGuid(config.ActiveSpatialAudioFormat());
        if (!IsNullGuid(defaultFormat)) info.defaultFormat = defaultFormat;
        if (!IsNullGuid(activeFormat)) info.activeFormat = activeFormat;
        if (info.supported) {
            // Same list as Settings > Sound: IsSpatialAudioFormatSupported also accepts formats installed but
            // unlicensed (Dolby Access, DTS Sound Unbound), which Windows doesn't show.
            std::vector<std::wstring> offered;
            const bool listed = ReadOfferedSpatialFormats(endpointId, offered);
            for (const SpatialFormat& format : KnownSpatialFormats()) {
                // The current default always counts; otherwise use the Windows list, and only if that property
                // could not be read fall back to asking the API per format.
                bool available = SameGuid(format.subtype, info.defaultFormat);
                if (!available && listed) {
                    available = std::find(offered.begin(), offered.end(), format.subtype) != offered.end();
                } else if (!available) {
                    try {
                        available = config.IsSpatialAudioFormatSupported(format.subtype);
                    } catch (...) {
                    }
                }
                if (available) info.formats.push_back(format);
            }
        }
        info.available = true;
    } catch (...) {
        info = SpatialInfo{};
    }
    return info;
}

// Starts the change and returns immediately; done receives the SetDefaultSpatialAudioFormatStatus value (0 = success)
// or kSpatialCallFailed, possibly on a thread-pool thread. Config is captured so the object outlives the operation.
bool BeginSetSpatialFormat(const std::wstring& endpointId, const std::wstring& subtype, std::function<void(int)> done) {
    try {
        SpatialAudioDeviceConfiguration config = Open(endpointId);
        IAsyncOperation<SetDefaultSpatialAudioFormatResult> operation =
            config.SetDefaultSpatialAudioFormatAsync(subtype);
        operation.Completed([config, done = std::move(done)](
                                IAsyncOperation<SetDefaultSpatialAudioFormatResult> const& sender, AsyncStatus status) {
            int result = kSpatialCallFailed;
            if (status == AsyncStatus::Completed) {
                try {
                    result = static_cast<int>(sender.GetResults().Status());
                } catch (...) {
                }
            }
            done(result);
        });
        return true;
    } catch (...) {
        return false;
    }
}

// Same change, but waits up to 15 s for Windows (command line path, so no UI thread is blocked).
int SetSpatialFormatBlocking(const std::wstring& endpointId, const std::wstring& subtype) {
    try {
        SpatialAudioDeviceConfiguration config = Open(endpointId);
        IAsyncOperation<SetDefaultSpatialAudioFormatResult> operation =
            config.SetDefaultSpatialAudioFormatAsync(subtype);
        if (operation.wait_for(std::chrono::seconds(15)) != AsyncStatus::Completed) return kSpatialCallFailed;
        return static_cast<int>(operation.GetResults().Status());
    } catch (...) {
        return kSpatialCallFailed;
    }
}

// Name and text arrays are indexed by the numeric SetDefaultSpatialAudioFormatStatus value, so keep their order.
const wchar_t* SpatialStatusName(int status) {
    static constexpr const wchar_t* names[] = {L"Succeeded", L"AccessDenied", L"LicenseExpired",
                                               L"LicenseNotValidForAudioEndpoint", L"NotSupportedOnAudioEndpoint",
                                               L"UnknownError"};
    return status >= 0 && status < 6 ? names[status] : L"CallFailed";
}

const wchar_t* SpatialStatusText(int status) {
    static constexpr const wchar_t* texts[] = {TrNoop(L"succeeded"), TrNoop(L"access denied"), TrNoop(L"license expired"),
                                               TrNoop(L"license not valid for this output"),
                                               TrNoop(L"format not supported by this output"), TrNoop(L"unknown error")};
    return status >= 0 && status < 6 ? Tr(texts[status]) : Tr(L"the Windows audio service didn't respond");
}

// Subscribes to external changes (Windows Sound settings, other apps) and forwards them as a window message, so the
// UI thread can refresh without touching WinRT objects from a callback thread.
void WatchSpatialConfiguration(const std::wstring& endpointId, HWND target, UINT message) {
    StopSpatialWatch();
    if (endpointId.empty()) return;
    try {
        g_watchConfig = Open(endpointId);
        g_watchRevoker = g_watchConfig.ConfigurationChanged(
            winrt::auto_revoke, [target, message](auto&&, auto&&) { PostMessageW(target, message, 0, 0); });
    } catch (...) {
        StopSpatialWatch();
    }
}

void StopSpatialWatch() {
    g_watchRevoker = {};
    g_watchConfig = nullptr;
}

// Called on exit: drops the change subscription and the cached WinRT factories so they are released in a known order.
void ShutdownWinRt() {
    StopSpatialWatch();
    winrt::clear_factory_cache();
}

// GetCurrentPackageFullName reports APPMODEL_ERROR_NO_PACKAGE for a plain unpackaged exe.
bool RunningPackaged() {
    UINT32 length = 0;
    return GetCurrentPackageFullName(&length, nullptr) != APPMODEL_ERROR_NO_PACKAGE;
}

// Tells a user launch from the background startup task by looking at the MSIX activation kind.
bool LaunchedFromPackage() {
    if (!RunningPackaged()) return false;
    try {
        using winrt::Windows::ApplicationModel::Activation::ActivationKind;
        const auto args = winrt::Windows::ApplicationModel::AppInstance::GetActivatedEventArgs();
        return !args || args.Kind() != ActivationKind::StartupTask;
    } catch (const winrt::hresult_error&) {
        return false;
    }
}
}
