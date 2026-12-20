// Maximus Audio system effect (sAPO): the COM object that Windows loads into the audio engine process (audiodg.exe)
// and that runs the Maximus engine on every playback or microphone stream of an enabled endpoint.
// Three parts live here:
//   - the settings plumbing: one watcher thread per process reads the registry values written by the tray app and
//     publishes them to all APO instances without locks;
//   - the COM object: format negotiation, LockForProcess (where all allocation happens) and the real-time
//     APOProcess path, delimited by AVRT_CODE_BEGIN and AVRT_CODE_END;
//   - the COM server entry points (class factories, registration).
// Threading: APOProcess runs on the audio engine thread and must not allocate, block, take a lock or log. Everything
// else may run on arbitrary COM threads and is serialized by g_watcherLock and g_settingsLock.
#include <initguid.h>
#include "MaximusAPO.h"
#include "MaximusSettings.h"
#include "EffectPack.h"
#include <TraceLoggingProvider.h>
#include <winmeta.h>
#include <wrl/client.h>
#if defined(_M_X64) || defined(_M_IX86)
#include <xmmintrin.h>
#endif
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <new>
#include <string>
#include <vector>

// Live objects plus LockServer calls; DllCanUnloadNow refuses to unload the DLL while this is not zero.
static std::atomic<LONG> g_serverLocks{0};

// ---- Diagnostics: ETW and debugger output -----------------------------------------------------------------------

// ETW provider "MaximusAudio.APO" (GUID derived from the name, EventSource convention):
//   logman start MaximusApo -p {dcb38dfc-eacd-5ce2-390d-832548ef4e56} -o maximus.etl -ets
TRACELOGGING_DEFINE_PROVIDER(g_maximusTraceProvider, "MaximusAudio.APO",
    (0xdcb38dfc, 0xeacd, 0x5ce2, 0x39, 0x0d, 0x83, 0x25, 0x48, 0xef, 0x4e, 0x56));

namespace {
SRWLOCK g_traceLock = SRWLOCK_INIT;
bool g_traceRegistered = false;

// The ETW callback lives in this DLL: unregister the provider before the DLL unloads.
struct TraceProviderGuard {
    ~TraceProviderGuard() {
        AcquireSRWLockExclusive(&g_traceLock);
        if (g_traceRegistered) {
            TraceLoggingUnregister(g_maximusTraceProvider);
            g_traceRegistered = false;
        }
        ReleaseSRWLockExclusive(&g_traceLock);
    }
} g_traceProviderGuard;
}

// Diagnostics go to ETW and OutputDebugString (DebugView, Capture Global Win32) because the audio engine
// runs in audiodg.exe (session 0). Never call from APOProcess (real-time path).
static void ApoTrace(const wchar_t* format, ...) noexcept {
    static constexpr wchar_t prefix[] = L"[MaximusAPO] ";
    constexpr size_t prefixLength = std::size(prefix) - 1;
    wchar_t message[512];
    wcscpy_s(message, prefix);
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(message + prefixLength, std::size(message) - prefixLength, _TRUNCATE, format, args);
    va_end(args);
    OutputDebugStringW(message);

    AcquireSRWLockExclusive(&g_traceLock);
    if (!g_traceRegistered) g_traceRegistered = SUCCEEDED(TraceLoggingRegister(g_maximusTraceProvider));
    if (g_traceRegistered) {
        TraceLoggingWrite(g_maximusTraceProvider, "Trace",
                          TraceLoggingLevel(WINEVENT_LEVEL_INFO),
                          TraceLoggingUInt32(GetCurrentProcessId(), "ProcessId"),
                          TraceLoggingWideString(message + prefixLength, "Message"));
    }
    ReleaseSRWLockExclusive(&g_traceLock);
}

// One-line description of a media type for the trace, to see what the audio engine asks the APO to accept.
static void DescribeFormat(IAudioMediaType* type, wchar_t* text, size_t count) noexcept {
    UNCOMPRESSEDAUDIOFORMAT format{};
    if (!type) {
        swprintf_s(text, count, L"(none)");
    } else if (FAILED(type->GetUncompressedAudioFormat(&format))) {
        swprintf_s(text, count, L"(compressed or unreadable format)");
    } else {
        swprintf_s(text, count, L"%lu ch. %.0f Hz %lu/%lu bits type=%lu mask=0x%lX",
                   format.dwSamplesPerFrame, format.fFramesPerSecond, format.dwValidBitsPerSample,
                   format.dwBytesPerSampleContainer * 8, format.guidFormatType.Data1, format.dwChannelMask);
    }
}

// ---- Shared settings: registry watcher and lock-free publication ------------------------------------------------

// One thread per process watches HKLM\SOFTWARE\MaximusAudio and publishes the settings to all instances.
namespace {
// Snapshot of everything the tray app stores in the registry. Comparing two snapshots tells the watcher which groups
// changed, so only those are republished to the audio threads.
struct SharedSettings {
    uint32_t mode = maximus_settings::kDefaultOutputMode;
    uint32_t profile = maximus_settings::kDefaultProfile;
    DWORD scene3d = 0;
    DWORD preamps = 0;
    MaximusSoundSettings sound = maximus_eq::defaults;
    MaximusRoom room = maximus_room::Default();
    MaximusRoomLayout roomLayout = maximus_room_layout::Default(room);
    MaximusParametricEq peq = maximus_peq::off;
    MaximusOutputOptions output = maximus_output::defaults;
    std::vector<std::wstring> disabled;
    std::vector<std::wstring> spatialOff; // outputs without Maximus spatial sound (effects kept)
    bool operator==(const SharedSettings& other) const {
        return mode == other.mode && profile == other.profile && scene3d == other.scene3d &&
               preamps == other.preamps && disabled == other.disabled && spatialOff == other.spatialOff &&
               maximus_eq::words(sound) == maximus_eq::words(other.sound) &&
               maximus_eq::words(room) == maximus_eq::words(other.room) &&
               maximus_eq::words(roomLayout) == maximus_eq::words(other.roomLayout) &&
               maximus_eq::words(peq) == maximus_eq::words(other.peq) &&
               maximus_eq::words(output) == maximus_eq::words(other.output);
    }
};

// A value that one thread publishes and the audio callbacks read. Single writer under g_settingsLock. The callback
// never waits: if the two revision reads differ, it keeps its previous value and retries on the next block.
template <class T>
class Published {
public:
    // Seqlock: the revision is odd while the words are being written, so a reader can tell that its copy is torn.
    void Publish(const T& value) noexcept {
        const auto words = maximus_eq::words(value);
        ++m_revision;
        for (size_t i = 0; i < words.size(); ++i) m_words[i].store(words[i]);
        ++m_revision;
    }

    // True only when a new, consistent value was copied; applied then holds the revision that was read.
    bool Read(uint32_t& applied, T& value) const noexcept {
        const auto version = m_revision.load();
        if (version == applied || (version & 1u)) return false;
        maximus_eq::Words<T> words;
        for (size_t i = 0; i < words.size(); ++i) words[i] = m_words[i].load();
        if (version != m_revision.load()) return false;
        value = std::bit_cast<T>(words);
        applied = version;
        return true;
    }

private:
    std::atomic<uint32_t> m_revision{0};
    std::array<std::atomic<uint32_t>, maximus_eq::Words<T>{}.size()> m_words{};
};
// The audio thread reads these, so the atomics must never fall back to a lock.
static_assert(std::atomic<uint32_t>::is_always_lock_free);
// One channel per settings group, each polled once per block by every instance.
Published<MaximusSoundSettings> g_sound;
Published<MaximusRoom> g_room;
Published<MaximusRoomLayout> g_roomLayout;
Published<MaximusParametricEq> g_peq;
Published<MaximusOutputOptions> g_output;

// Handed to the watcher thread: the stop event it will close, the DLL it keeps loaded while it runs, and the
// generation it is allowed to publish for.
struct WatcherContext {
    HANDLE   stop;
    HMODULE  module;
    uint32_t generation;
};

// Keys of the endpoint FX property store (the format id is the CLSID of this APO): fallbacks for the endpoint id and
// for the capture flag when the device collection does not provide them.
const PROPERTYKEY kPkeyFxEndpointId = {CLSID_MaximusAPO, 1};
const PROPERTYKEY kPkeyFxCapture = {CLSID_MaximusAPO, 2};

// Lock order: g_watcherLock, then g_settingsLock. The watcher thread only takes g_settingsLock.
SRWLOCK                         g_settingsLock = SRWLOCK_INIT; // guards g_settings, g_controls, g_generation, endpoint
SRWLOCK                         g_watcherLock = SRWLOCK_INIT;  // guards instance registration and watcher start/stop
SharedSettings                  g_settings;
std::vector<MaximusApoControl*> g_controls;
uint32_t                        g_generation = 0;              // only the thread of the current generation publishes
HANDLE                          g_watcherStop = nullptr;

// Canonical lowercase "{GUID}"; also accepts an endpoint ID such as "{0.0.0.00000000}.{GUID}".
std::wstring NormalizeEndpointId(const wchar_t* text) {
    if (!text) return {};
    const wchar_t* brace = std::wcsrchr(text, L'{');
    GUID guid{};
    if (!brace || FAILED(IIDFromString(brace, &guid))) return {};
    wchar_t canonical[40]{};
    StringFromGUID2(guid, canonical, static_cast<int>(std::size(canonical)));
    for (wchar_t& c : canonical) c = static_cast<wchar_t>(std::towlower(c));
    return canonical;
}

// Reads a REG_MULTI_SZ list of endpoint ids, normalized. A value larger than 64 KB is ignored to keep the read bounded.
void ReadEndpointList(HKEY key, const wchar_t* name, std::vector<std::wstring>& ids, bool* keyDeleted) noexcept {
    DWORD type = 0, bytes = 0;
    LSTATUS st = RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes);
    if (st == ERROR_KEY_DELETED) *keyDeleted = true;
    if (st != ERROR_SUCCESS || type != REG_MULTI_SZ || bytes == 0 || bytes > 64 * 1024) return;
    try {
        // Two extra zeros keep the list terminated even if the stored value is not.
        std::vector<wchar_t> buffer(bytes / sizeof(wchar_t) + 2, L'\0');
        DWORD size = bytes;
        st = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(buffer.data()), &size);
        if (st == ERROR_SUCCESS && type == REG_MULTI_SZ) {
            for (const wchar_t* entry = buffer.data(); *entry; entry += std::wcslen(entry) + 1) {
                std::wstring id = NormalizeEndpointId(entry);
                if (!id.empty()) ids.push_back(std::move(id));
            }
        }
    } catch (...) {
        ids.clear();
    }
}

// Reads every group into one snapshot. A missing or invalid value keeps its default and is logged, so a damaged key
// can never stop the audio. keyDeleted tells the caller that the key vanished and must be reopened.
SharedSettings ReadSettings(HKEY key, bool* keyDeleted) noexcept {
    SharedSettings settings;
    *keyDeleted = false;
    if (!key) return settings;
    auto readDword = [&](const wchar_t* name, uint32_t maximum, uint32_t& target) {
        DWORD value = 0, size = sizeof(value), type = 0;
        const LSTATUS st = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(&value), &size);
        if (st == ERROR_KEY_DELETED) *keyDeleted = true;
        if (st == ERROR_SUCCESS && type == REG_DWORD && size == sizeof(value) && value <= maximum) target = value;
    };
    readDword(maximus_settings::kOutputModeValue, MAXIMUS_OUTPUT_COUNT - 1, settings.mode);
    readDword(maximus_settings::kProfileValue, MAXIMUS_PROFILE_COUNT - 1, settings.profile);
    const auto sceneStatus = maximus_settings::ReadOptionalDword(key, maximus_settings::kSceneValue, maximus_settings::kSceneMax, settings.scene3d);
    if (sceneStatus == ERROR_KEY_DELETED) *keyDeleted = true;
    else if (sceneStatus != ERROR_SUCCESS) ApoTrace(L"Invalid Scene3D (%ld): neutral orientation", sceneStatus);
    const auto preampStatus = maximus_settings::ReadPreamps(key, settings.preamps);
    if (preampStatus == ERROR_KEY_DELETED) *keyDeleted = true;
    else if (preampStatus != ERROR_SUCCESS) ApoTrace(L"Invalid PreampModels (%ld): neutral preamps", preampStatus);
    const LSTATUS eqStatus = maximus_settings::ReadSound(key, settings.sound);
    if (eqStatus == ERROR_KEY_DELETED) *keyDeleted = true;
    else if (eqStatus != ERROR_SUCCESS) ApoTrace(L"Cannot read sound settings (%ld), EQ and mixer disabled", eqStatus);
    const LSTATUS roomStatus = maximus_settings::ReadRoom(key, settings.room);
    if (roomStatus == ERROR_KEY_DELETED) *keyDeleted = true;
    else if (roomStatus != ERROR_SUCCESS) ApoTrace(L"Invalid Room (%ld): default room", roomStatus);
    const LSTATUS layoutStatus = maximus_settings::ReadRoomLayout(key, settings.room, settings.roomLayout);
    if (layoutStatus == ERROR_KEY_DELETED) *keyDeleted = true;
    else if (layoutStatus != ERROR_SUCCESS) ApoTrace(L"Invalid RoomLayout (%ld): automatic speaker layout", layoutStatus);
    const LSTATUS peqStatus = maximus_settings::ReadParametricEq(key, settings.peq);
    if (peqStatus == ERROR_KEY_DELETED) *keyDeleted = true;
    else if (peqStatus != ERROR_SUCCESS) ApoTrace(L"Invalid ParametricEq (%ld): no Auto EQ", peqStatus);
    const LSTATUS outputStatus = maximus_settings::ReadOutputOptions(key, settings.output);
    if (outputStatus == ERROR_KEY_DELETED) *keyDeleted = true;
    else if (outputStatus != ERROR_SUCCESS) ApoTrace(L"Invalid OutputOptions (%ld): neutral output options", outputStatus);
    ReadEndpointList(key, maximus_settings::kDisabledEndpointsValue, settings.disabled, keyDeleted);
    ReadEndpointList(key, maximus_settings::kSpatialOffEndpointsValue, settings.spatialOff, keyDeleted);
    return settings;
}

bool Contains(const std::vector<std::wstring>& ids, const wchar_t* endpoint) noexcept {
    if (!endpoint[0]) return false;
    for (const std::wstring& id : ids) {
        if (id == endpoint) return true;
    }
    return false;
}

// Builds the packed control word of one instance (layout in MaximusApoControl): the global mode, profile, scene and
// preamps, plus the per-output switches. The caller holds g_settingsLock.
uint32_t PackControlLocked(const MaximusApoControl& control) noexcept {
    const bool enabled = !Contains(g_settings.disabled, control.endpoint);
    const bool spatial = !Contains(g_settings.spatialOff, control.endpoint);
    return (g_settings.mode & 0xFFu) | ((g_settings.profile & 0xFFu) << 8) |
           (enabled ? MaximusApoControl::kEnabled : 0u) | (g_settings.scene3d << 17) |
           MaximusApoControl::kValid | MaximusApoControl::PackPreamps(g_settings.preamps) |
           (spatial ? MaximusApoControl::kSpatial : 0u);
}

// Effects advertised to Windows (Settings > Sound, communication apps). Never AEC, NS or AGC.
enum : uint32_t { kFxEqualizer = 1u, kFxHeadphones = 2u, kFxSurround = 4u, kFxEnvironment = 8u, kFxCompression = 16u };

// Spatial effects are advertised only for a stereo playback output with Maximus spatial sound on; the equalizer is
// advertised for any output that has an active EQ.
uint32_t EffectBitsLocked(const MaximusApoControl& control) noexcept {
    if (Contains(g_settings.disabled, control.endpoint)) return 0;
    const MaximusSoundSettings& sound = g_settings.sound;
    uint32_t bits = sound.eq.enabled && !maximus_eq::is_flat(sound.eq) ? kFxEqualizer : 0u;
    if (!control.capture && !maximus_peq::is_off(g_settings.peq)) bits |= kFxEqualizer;
    if (control.capture || !control.stereo || Contains(g_settings.spatialOff, control.endpoint)) return bits;
    bits |= g_settings.mode == MAXIMUS_OUTPUT_BINAURAL || g_settings.mode == MAXIMUS_OUTPUT_CROSSFEED ? kFxHeadphones : kFxSurround;
    if (sound.ambience_percent > 0) bits |= kFxEnvironment;
    if (g_settings.profile == MAXIMUS_PROFILE_NIGHT) bits |= kFxCompression;
    return bits;
}

// Republishes the control word for the audio thread (release store) and, if the advertised effects list changed,
// signals the event that Windows is waiting on.
void RefreshControlLocked(MaximusApoControl& control) noexcept {
    control.packed.store(PackControlLocked(control), std::memory_order_release);
    if (!control.effectsChanged) return;
    const uint32_t effects = EffectBitsLocked(control);
    if (effects == control.effects) return;
    control.effects = effects;
    SetEvent(control.effectsChanged);
}

// Decodes the 3D scene code of the control word into a head pose on a 15 degree grid: azimuth index 6 gives zero yaw
// and elevation index 4 gives zero pitch.
void SceneAngles(uint32_t control, float& yaw, float& pitch) noexcept {
    const DWORD code = (control >> 17) & 127u;
    constexpr float step = 0.261799388f; // 15 degrees in radians.
    yaw = (maximus_settings::AzimuthIndex(code) - 6) * step;
    pitch = (4 - maximus_settings::ElevationIndex(code)) * step;
}

// Called by the watcher with a fresh snapshot: publishes only the groups that changed, then refreshes the control word
// of every registered instance (the per-output switches may have changed even when the rest did not).
void PublishSettings(SharedSettings&& settings, uint32_t generation) noexcept {
    wchar_t summary[400]{};
    AcquireSRWLockExclusive(&g_settingsLock);
    if (generation != g_generation) {
        // Old thread still stopping: its read may be stale.
        ReleaseSRWLockExclusive(&g_settingsLock);
        return;
    }
    const bool changed = !(settings == g_settings);
    if (changed) {
        if (maximus_eq::words(settings.sound) != maximus_eq::words(g_settings.sound)) g_sound.Publish(settings.sound);
        if (maximus_eq::words(settings.room) != maximus_eq::words(g_settings.room)) g_room.Publish(settings.room);
        if (maximus_eq::words(settings.roomLayout) != maximus_eq::words(g_settings.roomLayout)) g_roomLayout.Publish(settings.roomLayout);
        if (maximus_eq::words(settings.peq) != maximus_eq::words(g_settings.peq)) g_peq.Publish(settings.peq);
        if (maximus_eq::words(settings.output) != maximus_eq::words(g_settings.output)) g_output.Publish(settings.output);
        g_settings = std::move(settings);
        swprintf_s(summary, L"mode=%u profile=%u, effect transparent on %zu output(s)",
                   g_settings.mode, g_settings.profile, g_settings.disabled.size());
        for (const std::wstring& id : g_settings.disabled) {
            wcsncat_s(summary, L" ", _TRUNCATE);
            wcsncat_s(summary, id.c_str(), _TRUNCATE);
        }
    }
    for (MaximusApoControl* control : g_controls) RefreshControlLocked(*control);
    ReleaseSRWLockExclusive(&g_settingsLock);
    if (changed) ApoTrace(L"Settings: %s", summary);
}

// Watcher thread loop: arm the registry notification, read, publish, wait. If the key cannot be opened or watched it
// polls every 5 seconds instead, and the defaults apply until the key exists. It ends when the stop event is
// signaled, and gives back its own reference on the DLL as it exits.
DWORD WINAPI SettingsWatcher(void* parameter) {
    auto* context = static_cast<WatcherContext*>(parameter);
    const HANDLE stop = context->stop;
    const HMODULE module = context->module;
    const uint32_t generation = context->generation;
    delete context;

    const HANDLE changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HKEY key = nullptr;
    LSTATUS lastOpen = ERROR_SUCCESS;
    for (;;) {
        if (!key) {
            const LSTATUS st = RegOpenKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0,
                                             KEY_QUERY_VALUE | KEY_NOTIFY | KEY_WOW64_64KEY, &key);
            if (st != ERROR_SUCCESS) key = nullptr;
            if (st != lastOpen) {
                ApoTrace(L"Settings: HKLM\\%s %s (%ld)", maximus_settings::kKeyPath,
                         st == ERROR_SUCCESS ? L"watched" : L"inaccessible, using defaults", st);
            }
            lastOpen = st;
        }
        // Arm the notification before reading so no change can slip in between.
        bool armed = false;
        if (key && changed) {
            armed = RegNotifyChangeKeyValue(key, FALSE, REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_THREAD_AGNOSTIC,
                                            changed, TRUE) == ERROR_SUCCESS;
        }
        bool deleted = false;
        PublishSettings(ReadSettings(key, &deleted), generation);
        if (key && (deleted || !armed)) {
            RegCloseKey(key);
            key = nullptr;
            armed = false;
            lastOpen = ERROR_KEY_DELETED;
        }
        const HANDLE handles[2] = {stop, changed};
        const DWORD wait = WaitForMultipleObjects(armed ? 2 : 1, handles, FALSE, armed ? INFINITE : 5000);
        if (wait != WAIT_OBJECT_0 + 1 && wait != WAIT_TIMEOUT) break;
    }
    if (key) RegCloseKey(key);
    if (changed) CloseHandle(changed);
    CloseHandle(stop);
    // The thread holds a reference on the DLL, so it cannot unload before the thread exits.
    FreeLibraryAndExitThread(module, 0);
}

// Adds an instance to the list that receives published settings. The first instance of the process also reads the
// registry synchronously and starts the watcher thread, which holds a reference on the DLL so it cannot unload under it.
bool RegisterControl(MaximusApoControl* control) noexcept {
    AcquireSRWLockExclusive(&g_watcherLock);
    uint32_t generation = 0;
    if (!g_watcherStop) {
        AcquireSRWLockExclusive(&g_settingsLock);
        generation = ++g_generation;
        ReleaseSRWLockExclusive(&g_settingsLock);
        // First instance in the process: read immediately, since LockForProcess may follow right away.
        HKEY key = nullptr;
        bool deleted = false;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY,
                          &key) != ERROR_SUCCESS) {
            key = nullptr;
        }
        PublishSettings(ReadSettings(key, &deleted), generation);
        if (key) RegCloseKey(key);
    }

    bool registered = false;
    AcquireSRWLockExclusive(&g_settingsLock);
    try {
        g_controls.push_back(control);
        registered = true;
    } catch (...) {
    }
    RefreshControlLocked(*control);
    ReleaseSRWLockExclusive(&g_settingsLock);

    if (registered && !g_watcherStop) {
        HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        auto* context = new (std::nothrow) WatcherContext{stop, nullptr, generation};
        if (stop && context &&
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&SettingsWatcher),
                               &context->module)) {
            const HANDLE thread = CreateThread(nullptr, 0, SettingsWatcher, context, 0, nullptr);
            if (thread) {
                CloseHandle(thread);
                g_watcherStop = stop;
                stop = nullptr;
                context = nullptr;
            } else {
                FreeLibrary(context->module);
            }
        }
        if (!g_watcherStop) {
            const DWORD error = GetLastError();
            ApoTrace(L"Settings: monitoring unavailable (%lu), keeping the values read at startup", error);
        }
        delete context;
        if (stop) CloseHandle(stop);
    }
    ReleaseSRWLockExclusive(&g_watcherLock);
    return registered;
}

// Removes an instance; when the last one goes the watcher is told to stop.
void UnregisterControl(MaximusApoControl* control) noexcept {
    AcquireSRWLockExclusive(&g_watcherLock);
    AcquireSRWLockExclusive(&g_settingsLock);
    g_controls.erase(std::remove(g_controls.begin(), g_controls.end(), control), g_controls.end());
    const bool last = g_controls.empty();
    ReleaseSRWLockExclusive(&g_settingsLock);
    if (last && g_watcherStop) {
        // The thread closes the event itself; no wait, so no deadlock risk at unload.
        SetEvent(g_watcherStop);
        g_watcherStop = nullptr;
    }
    ReleaseSRWLockExclusive(&g_watcherLock);
}
}

// ---- COM object: construction, identity and format negotiation ---------------------------------------------------

// CBaseAudioProcessingObject calls CreateAudioMediaTypeFromUncompressedAudioFormat, normally provided by
// audiomediatypecrt.lib, which needs static ATL (atls.lib, missing from the Build Tools). Provided here instead.
namespace {
class CMaximusAudioMediaType final : public IAudioMediaType {
public:
    explicit CMaximusAudioMediaType(const UNCOMPRESSEDAUDIOFORMAT& fmt) : m_fmt(fmt) {
        WAVEFORMATEX& wf = m_wfx.Format;
        wf.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
        wf.nChannels       = static_cast<WORD>(fmt.dwSamplesPerFrame);
        wf.nSamplesPerSec  = static_cast<DWORD>(fmt.fFramesPerSecond);
        wf.wBitsPerSample  = static_cast<WORD>(fmt.dwBytesPerSampleContainer * 8);
        wf.nBlockAlign     = static_cast<WORD>(wf.nChannels * fmt.dwBytesPerSampleContainer);
        wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
        wf.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        m_wfx.Samples.wValidBitsPerSample = static_cast<WORD>(fmt.dwValidBitsPerSample);
        m_wfx.dwChannelMask = fmt.dwChannelMask;
        m_wfx.SubFormat     = fmt.guidFormatType;
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioMediaType)) {
            *ppv = static_cast<IAudioMediaType*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return m_ref.fetch_add(1, std::memory_order_relaxed) + 1; }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG cnt = m_ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (cnt == 0) delete this;
        return cnt;
    }

    STDMETHODIMP IsCompressedFormat(BOOL* pfCompressed) override {
        if (!pfCompressed) return E_POINTER;
        *pfCompressed = FALSE;
        return S_OK;
    }
    STDMETHODIMP IsEqual(IAudioMediaType* pOther, DWORD* pdwFlags) override {
        if (!pOther || !pdwFlags) return E_POINTER;
        *pdwFlags = 0;
        UNCOMPRESSEDAUDIOFORMAT o{};
        HRESULT hr = pOther->GetUncompressedAudioFormat(&o);
        if (FAILED(hr)) return hr;
        if (o.guidFormatType == m_fmt.guidFormatType) *pdwFlags |= AUDIOMEDIATYPE_EQUAL_FORMAT_TYPES;
        if (o.dwSamplesPerFrame == m_fmt.dwSamplesPerFrame &&
            o.dwBytesPerSampleContainer == m_fmt.dwBytesPerSampleContainer &&
            o.dwValidBitsPerSample == m_fmt.dwValidBitsPerSample &&
            o.fFramesPerSecond == m_fmt.fFramesPerSecond &&
            o.dwChannelMask == m_fmt.dwChannelMask) {
            *pdwFlags |= AUDIOMEDIATYPE_EQUAL_FORMAT_DATA | AUDIOMEDIATYPE_EQUAL_FORMAT_USER_DATA;
        }
        return S_OK;
    }
    const WAVEFORMATEX* STDMETHODCALLTYPE GetAudioFormat() override { return &m_wfx.Format; }
    STDMETHODIMP GetUncompressedAudioFormat(UNCOMPRESSEDAUDIOFORMAT* pFmt) override {
        if (!pFmt) return E_POINTER;
        *pFmt = m_fmt;
        return S_OK;
    }

private:
    std::atomic<ULONG>      m_ref{1};
    UNCOMPRESSEDAUDIOFORMAT m_fmt;
    WAVEFORMATEXTENSIBLE    m_wfx{};
};
}

STDAPI CreateAudioMediaTypeFromUncompressedAudioFormat(
    const UNCOMPRESSEDAUDIOFORMAT* pUncompressedAudioFormat,
    IAudioMediaType** ppIAudioMediaType)
{
    if (!pUncompressedAudioFormat || !ppIAudioMediaType) return E_POINTER;
    *ppIAudioMediaType = new (std::nothrow) CMaximusAudioMediaType(*pUncompressedAudioFormat);
    return *ppIAudioMediaType ? S_OK : E_OUTOFMEMORY;
}

// No instance limit: the audio engine creates one instance per stream / mode.
// The flags ask for in-place processing and for the same channel count, sample rate and bit depth on both sides, so
// the APO never has to convert formats.
static CRegAPOProperties<1> Registration(REFCLSID clsid, const wchar_t* name) {
    return CRegAPOProperties<1>(clsid, name,
    L"MaximusAudio",
    1, 0, // Version 1.0
    __uuidof(IAudioProcessingObject),
    static_cast<APO_FLAG>(APO_FLAG_INPLACE | APO_FLAG_SAMPLESPERFRAME_MUST_MATCH |
                          APO_FLAG_FRAMESPERSECOND_MUST_MATCH | APO_FLAG_BITSPERSAMPLE_MUST_MATCH),
    1, 1, // Min/Max Input Connections
    1, 1, // Min/Max Output Connections
    DEFAULT_APOREG_MAXINSTANCES);
}
// The generic CLSID finds its direction from the endpoint; the two pack CLSIDs below have a fixed direction.
const CRegAPOProperties<1> CMaximusAPO::sm_RegProperties = Registration(CLSID_MaximusAPO, L"Maximus Audio");
// Default names from the INF ([Strings]); on a French system Windows shows the [Strings.000c] translation.
static const auto renderPackProperties = Registration(maximus_pack::renderApo, L"Maximus Audio - Playback");
static const auto capturePackProperties = Registration(maximus_pack::captureApo, L"Maximus Audio - Microphone");

// Without an outer object (no aggregation) the object is its own outer IUnknown. Creating an instance registers it
// for settings right away, so the first block already sees the current values.
CMaximusAPO::CMaximusAPO(IUnknown* outer, const CRegAPOProperties<1>& properties)
    : CBaseAudioProcessingObject(properties)
    , m_outer(outer ? outer : &m_inner)
    , m_capture(properties.m_Properties.clsid == maximus_pack::captureApo)
    , m_fixedFlow(properties.m_Properties.clsid != CLSID_MaximusAPO)
{
    g_serverLocks.fetch_add(1, std::memory_order_relaxed);
    m_control.capture = m_capture;
    m_controlRegistered = RegisterControl(&m_control);
    ApoTrace(L"%p creation%s", static_cast<void*>(this), outer ? L" (aggregated)" : L"");
}

CMaximusAPO::~CMaximusAPO() {
    ReleaseProcessingResources();
    if (m_controlRegistered) UnregisterControl(&m_control);
    if (m_control.effectsChanged) CloseHandle(m_control.effectsChanged); // no access after unregistration
    g_serverLocks.fetch_sub(1, std::memory_order_relaxed);
    ApoTrace(L"%p destruction", static_cast<void*>(this));
}

// Frees everything LockForProcess allocated; safe to call repeatedly.
void CMaximusAPO::ReleaseProcessingResources() noexcept {
    std::vector<maximus_dsp::ChannelStrip>().swap(m_captureStrips);
    m_capturePairCount = 0;
    m_latency.store(0, std::memory_order_relaxed);
    if (m_engine) {
        maximus_destroy(m_engine);
        m_engine = nullptr;
    }
    delete[] m_scratch;
    m_scratch = nullptr;
    m_scratchFrames = 0;
}

// Last device in the collection. The property stores provided by audiodg are the fallback.
// Works out which endpoint and direction this instance serves and stores the endpoint id in the control record, so the
// per-output switches (effect disabled, spatial sound off) apply to it.
void CMaximusAPO::IdentifyEndpoint(const APOInitSystemEffects& init) {
    std::wstring id;
    EDataFlow flow = eAll;
    const wchar_t* source = L"unknown, effect always active";
    if (init.pDeviceCollection) {
        UINT count = 0;
        Microsoft::WRL::ComPtr<IMMDevice> device;
        if (SUCCEEDED(init.pDeviceCollection->GetCount(&count)) && count > 0 &&
            SUCCEEDED(init.pDeviceCollection->Item(count - 1, &device)) && device) {
            Microsoft::WRL::ComPtr<IMMEndpoint> endpoint;
            if (SUCCEEDED(device.As(&endpoint))) {
                if (FAILED(endpoint->GetDataFlow(&flow))) flow = eAll;
            }
            LPWSTR deviceId = nullptr;
            if (SUCCEEDED(device->GetId(&deviceId)) && deviceId) {
                id = NormalizeEndpointId(deviceId);
                CoTaskMemFree(deviceId);
            }
        }
        if (!id.empty()) source = L"device collection";
    }
    // FxProperties: fallback only. A known render flow never becomes a microphone.
    if (flow == eAll && init.pAPOSystemEffectsProperties) {
        PROPVARIANT value{};
        if (SUCCEEDED(init.pAPOSystemEffectsProperties->GetValue(kPkeyFxCapture, &value)) &&
            value.vt == VT_UI4 && value.ulVal == 1) flow = eCapture;
        PropVariantClear(&value);
    }
    if (!m_fixedFlow) m_capture = flow == eCapture;
    auto readId = [](IPropertyStore* store, const PROPERTYKEY& key) {
        std::wstring result;
        PROPVARIANT value;
        PropVariantInit(&value);
        if (store && SUCCEEDED(store->GetValue(key, &value)) && value.vt == VT_LPWSTR) {
            result = NormalizeEndpointId(value.pwszVal);
        }
        PropVariantClear(&value);
        return result;
    };
    if (id.empty() && !(id = readId(init.pAPOEndpointProperties, PKEY_AudioEndpoint_GUID)).empty()) {
        source = L"PKEY_AudioEndpoint_GUID";
    }
    if (id.empty() && !(id = readId(init.pAPOSystemEffectsProperties, kPkeyFxEndpointId)).empty()) {
        source = L"FxProperties";
    }

    AcquireSRWLockExclusive(&g_settingsLock);
    wcsncpy_s(m_control.endpoint, id.c_str(), _TRUNCATE);
    m_control.capture = m_capture;
    RefreshControlLocked(m_control);
    const uint32_t control = m_control.packed.load(std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_settingsLock);
    ApoTrace(L"%p %s %s (%s): mode=%u profile=%u, effect %s, spatial sound %s", static_cast<void*>(this), m_capture ? L"microphone" : L"output",
             id.empty() ? L"?" : id.c_str(), source, control & 0xFFu, MaximusApoControl::Profile(control),
             (control & MaximusApoControl::kEnabled) ? L"active" : L"transparent",
             (control & MaximusApoControl::kSpatial) ? L"Maximus" : L"bypassed");
}

// COM aggregation: the public IUnknown methods forward to the outer object; CInnerUnknown (the non-delegating
// IUnknown) owns the real reference count.
STDMETHODIMP CMaximusAPO::QueryInterface(REFIID riid, void** ppv) {
    return m_outer->QueryInterface(riid, ppv);
}

STDMETHODIMP_(ULONG) CMaximusAPO::AddRef() {
    return m_outer->AddRef();
}

STDMETHODIMP_(ULONG) CMaximusAPO::Release() {
    return m_outer->Release();
}

STDMETHODIMP CMaximusAPO::CInnerUnknown::QueryInterface(REFIID riid, void** ppv) {
    return m_owner->NonDelegatingQueryInterface(riid, ppv);
}

STDMETHODIMP_(ULONG) CMaximusAPO::CInnerUnknown::AddRef() {
    return m_owner->NonDelegatingAddRef();
}

STDMETHODIMP_(ULONG) CMaximusAPO::CInnerUnknown::Release() {
    return m_owner->NonDelegatingRelease();
}

HRESULT CMaximusAPO::NonDelegatingQueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    IUnknown* found = nullptr;
    if (riid == __uuidof(IUnknown)) {
        found = &m_inner;
    } else if (riid == __uuidof(IAudioProcessingObject)) {
        found = static_cast<IAudioProcessingObject*>(this);
    } else if (riid == __uuidof(IAudioProcessingObjectRT)) {
        found = static_cast<IAudioProcessingObjectRT*>(this);
    } else if (riid == __uuidof(IAudioProcessingObjectConfiguration)) {
        found = static_cast<IAudioProcessingObjectConfiguration*>(this);
    } else if (riid == __uuidof(IAudioSystemEffects) || riid == __uuidof(IAudioSystemEffects2)) {
        found = static_cast<IAudioSystemEffects2*>(this);
    }
    wchar_t iid[64]{};
    StringFromGUID2(riid, iid, static_cast<int>(std::size(iid)));
    ApoTrace(L"%p QueryInterface %s : %s", static_cast<void*>(this), iid, found ? L"S_OK" : L"E_NOINTERFACE");
    *ppv = found;
    if (!found) return E_NOINTERFACE;
    found->AddRef(); // inner IUnknown: own refcount; other interfaces: the outer object when aggregated
    return S_OK;
}

ULONG CMaximusAPO::NonDelegatingAddRef() {
    return m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG CMaximusAPO::NonDelegatingRelease() {
    ULONG cnt = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (cnt == 0) delete this;
    return cnt;
}

// The audio engine may initialize an instance only to discover what it supports; either way the endpoint is
// identified here, and the base class is marked initialized once the init structure is large enough.
STDMETHODIMP CMaximusAPO::Initialize(UINT32 cbDataSize, BYTE* pbyData) {
    if (m_bIsLocked) return APOERR_APO_LOCKED;
    if (pbyData && cbDataSize == sizeof(APOInitSystemEffects2)) {
        const auto* init = reinterpret_cast<const APOInitSystemEffects2*>(pbyData);
        wchar_t mode[64]{};
        StringFromGUID2(init->AudioProcessingMode, mode, static_cast<int>(std::size(mode)));
        ApoTrace(L"%p Initialize SystemEffects2 mode=%s discovery=%d", static_cast<void*>(this), mode,
                 init->InitializeForDiscoveryOnly);
    } else {
        ApoTrace(L"%p Initialize size=%u", static_cast<void*>(this), cbDataSize);
    }
    if (pbyData && (cbDataSize == sizeof(APOInitSystemEffects2) || cbDataSize == sizeof(APOInitSystemEffects))) {
        // APOInitSystemEffects2 starts with the same fields as APOInitSystemEffects.
        try {
            IdentifyEndpoint(*reinterpret_cast<const APOInitSystemEffects*>(pbyData));
        } catch (...) {
            ApoTrace(L"%p device not identified (out of memory)", static_cast<void*>(this));
            return E_OUTOFMEMORY;
        }
    }
    if (pbyData && cbDataSize >= sizeof(APOInitBaseStruct)) {
        m_bIsInitialized = TRUE;
        return S_OK;
    }
    return E_INVALIDARG;
}

STDMETHODIMP CMaximusAPO::IsInputFormatSupported(
    IAudioMediaType* pOutputFormat,
    IAudioMediaType* pRequestedInputFormat,
    IAudioMediaType** ppSupportedInputFormat)
{
    // Rejecting multichannel formats (e.g. 7.1 with Windows spatial sound) breaks the device's audio graph,
    // so any Float32 is accepted (base class contract). 1 to MAXIMUS_MAX_CHANNELS channels are processed
    // (spatial sound in stereo only); beyond that the stream passes through unchanged.
    const HRESULT hr = CBaseAudioProcessingObject::IsInputFormatSupported(
        pOutputFormat, pRequestedInputFormat, ppSupportedInputFormat);
    wchar_t requested[128], opposite[128];
    DescribeFormat(pRequestedInputFormat, requested, std::size(requested));
    DescribeFormat(pOutputFormat, opposite, std::size(opposite));
    ApoTrace(L"%p IsInputFormatSupported [%s] output [%s] -> 0x%08lX", static_cast<void*>(this),
             requested, opposite, static_cast<unsigned long>(hr));
    return hr;
}

STDMETHODIMP CMaximusAPO::IsOutputFormatSupported(
    IAudioMediaType* pInputFormat,
    IAudioMediaType* pRequestedOutputFormat,
    IAudioMediaType** ppSupportedOutputFormat)
{
    const HRESULT hr = CBaseAudioProcessingObject::IsOutputFormatSupported(
        pInputFormat, pRequestedOutputFormat, ppSupportedOutputFormat);
    wchar_t requested[128], opposite[128];
    DescribeFormat(pRequestedOutputFormat, requested, std::size(requested));
    DescribeFormat(pInputFormat, opposite, std::size(opposite));
    ApoTrace(L"%p IsOutputFormatSupported [%s] input [%s] -> 0x%08lX", static_cast<void*>(this),
             requested, opposite, static_cast<unsigned long>(hr));
    return hr;
}

// Called when a stream starts, off the real-time path, so this is where everything is allocated: the playback engine
// and its scratch buffer, or the microphone strips. A playback format the engine cannot process (not 32-bit float,
// too many channels, unusual rate) is accepted and then passed through unchanged; a microphone must be 32-bit float.
STDMETHODIMP CMaximusAPO::LockForProcess(
    UINT32 u32NumInputConnections,
    APO_CONNECTION_DESCRIPTOR** ppInputConnections,
    UINT32 u32NumOutputConnections,
    APO_CONNECTION_DESCRIPTOR** ppOutputConnections)
{
    HRESULT hr = CBaseAudioProcessingObject::LockForProcess(
        u32NumInputConnections, ppInputConnections,
        u32NumOutputConnections, ppOutputConnections);
    if (FAILED(hr)) {
        ApoTrace(L"%p LockForProcess (base) -> 0x%08lX", static_cast<void*>(this), static_cast<unsigned long>(hr));
        return hr;
    }

    UNCOMPRESSEDAUDIOFORMAT fmt{};
    hr = ppInputConnections[0]->pFormat->GetUncompressedAudioFormat(&fmt);
    if (FAILED(hr)) {
        ApoTrace(L"%p LockForProcess unreadable format -> 0x%08lX", static_cast<void*>(this),
                 static_cast<unsigned long>(hr));
        CBaseAudioProcessingObject::UnlockForProcess();
        return hr;
    }
    m_channels   = fmt.dwSamplesPerFrame;
    m_sampleRate = static_cast<UINT32>(fmt.fFramesPerSecond);
    ApoTrace(L"%p LockForProcess %u ch. %u Hz, %u frames max, buffer %s", static_cast<void*>(this),
             m_channels, m_sampleRate, ppInputConnections[0]->u32MaxFrameCount,
             ppInputConnections[0]->pBuffer == ppOutputConnections[0]->pBuffer ? L"shared" : L"separate");

    ReleaseProcessingResources();
    const bool float32 = fmt.guidFormatType == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT &&
                         fmt.dwBytesPerSampleContainer == sizeof(float) && fmt.dwValidBitsPerSample == 32;
    if (m_capture) {
        // No playback engine for a microphone. Allocate the pitch and effect delay lines outside the callback.
        if (!float32 || !m_sampleRate) {
            CBaseAudioProcessingObject::UnlockForProcess();
            return APOERR_FORMAT_NOT_SUPPORTED;
        }
        m_soundRevision = 0;
        m_captureSetting = maximus_eq::defaults;
        if (m_channels >= 1 && m_channels <= MAXIMUS_MAX_CHANNELS) {
            try {
                m_capturePairCount = maximus_dsp::pair_channels(m_channels, fmt.dwChannelMask, m_capturePairs);
                m_captureStrips.resize(m_capturePairCount);
                for (auto& strip : m_captureStrips) strip.init(m_sampleRate);
            } catch (const std::bad_alloc&) {
                ReleaseProcessingResources();
                CBaseAudioProcessingObject::UnlockForProcess();
                return E_OUTOFMEMORY;
            }
        }
        return S_OK;
    }
    // Without a channel mask, 2 channels is still Windows' conventional stereo pair: the only case with spatial sound.
    const bool stereo = m_channels == 2 && (!fmt.dwChannelMask || fmt.dwChannelMask == KSAUDIO_SPEAKER_STEREO);
    AcquireSRWLockExclusive(&g_settingsLock);
    m_control.stereo = stereo;
    RefreshControlLocked(m_control);
    ReleaseSRWLockExclusive(&g_settingsLock);
    if (!float32 || m_channels < 1 || m_channels > MAXIMUS_MAX_CHANNELS || m_sampleRate < 8000 || m_sampleRate > 768000)
        return S_OK;

    // One engine block of interleaved frames; if this allocation fails the engine is not created either.
    const UINT32 maxFrames = ppInputConnections[0]->u32MaxFrameCount ? ppInputConnections[0]->u32MaxFrameCount : 1024;
    m_scratch = new (std::nothrow) float[static_cast<size_t>(maxFrames) * m_channels];
    m_scratchFrames = m_scratch ? maxFrames : 0;

    const uint32_t control = m_control.packed.load(std::memory_order_acquire);
    MaximusConfig cfg{};
    // Format and block size come from the stream; the room and sensor values are fixed estimates for the spatial model
    // and the head pose starts from the scene code of the control word.
    cfg.sample_rate        = m_sampleRate;
    cfg.max_block_frames   = maxFrames;
    cfg.output_mode        = static_cast<MaximusOutputMode>(control & 0xFFu);
    cfg.profile            = static_cast<MaximusContentProfile>(MaximusApoControl::Profile(control));
    cfg.true_peak_limit_db = -1.0f;
    cfg.real_room_rt60_s   = 0.35f;
    cfg.sensor_uncertainty = 0.12f;
    cfg.channels           = m_channels;
    cfg.channel_mask       = fmt.dwChannelMask;
    SceneAngles(control, cfg.head_yaw_rad, cfg.head_pitch_rad);

    m_engine = m_scratch ? maximus_create(&cfg) : nullptr;
    if (!m_engine) {
        ApoTrace(L"%p LockForProcess: cannot create the engine", static_cast<void*>(this));
        ReleaseProcessingResources();
        CBaseAudioProcessingObject::UnlockForProcess();
        return E_OUTOFMEMORY;
    }
    const bool enabled = (control & MaximusApoControl::kEnabled) != 0;
    maximus_set_preamp_model(m_engine, maximus_settings::OutputPreamp(MaximusApoControl::Preamps(control)));
    maximus_set_spatial(m_engine, (control & MaximusApoControl::kSpatial) != 0);
    // Revisions restart at zero so the first block applies every published group to the new engine.
    m_soundRevision = 0;
    m_roomRevision = 0;
    m_roomLayoutRevision = 0;
    m_peqRevision = 0;
    m_outputRevision = 0;
    // Start already at the target (no fade on the first block); later changes crossfade over 20 ms.
    m_wetGain = m_wetTarget = enabled ? 1.0f : 0.0f;
    m_fadeStep = 1.0f / (0.02f * static_cast<float>(m_sampleRate));
    m_idle = false;
    m_silentFrames = 0;
    m_tailFrames = m_sampleRate + m_sampleRate / 2; // longer than the maximum echo repeat (1.2 s)
    // Reported to Windows in units of 100 ns, so it can compensate for the delay of the look-ahead limiter.
    m_latency.store(static_cast<HNSTIME>(maximus_get_latency_frames(m_engine)) * 10000000 / m_sampleRate,
                    std::memory_order_relaxed);
    ApoTrace(L"%p engine ready: %u ch.%s, mode=%u profile=%u, effect %s", static_cast<void*>(this), m_channels,
             stereo ? L" (spatial sound)" : L"", control & 0xFFu, MaximusApoControl::Profile(control),
             enabled ? L"active" : L"transparent (disabled for this output)");
    return S_OK;
}

// Called when the stream stops: frees the engine and the buffers.
STDMETHODIMP CMaximusAPO::UnlockForProcess() {
    ApoTrace(L"%p UnlockForProcess", static_cast<void*>(this));
    ReleaseProcessingResources();
    return CBaseAudioProcessingObject::UnlockForProcess();
}

// ---- Real-time path: no allocation, no locks, no logging --------------------------------------------------------

#pragma AVRT_CODE_BEGIN
// Microphone path. Every channel pair has its own strip (preamp, pitch, effects, EQ) with the same settings. Returns
// BUFFER_SILENT only if the whole output is zero. When no stage is active the input is copied through unchanged.
APO_BUFFER_FLAGS CMaximusAPO::ProcessCapture(const float* in, float* out, UINT32 frames, bool silent) noexcept {
    g_sound.Read(m_soundRevision, m_captureSetting);
    const uint32_t control = m_control.packed.load(std::memory_order_acquire);
    const bool enabled = (control & MaximusApoControl::kEnabled) != 0;
    const bool useEq = enabled && m_captureSetting.eq.enabled;
    const MaximusPreampModel model = enabled ? maximus_settings::InputPreamp(MaximusApoControl::Preamps(control)) : MAXIMUS_PREAMP_CLEAN;
    for (auto& strip : m_captureStrips) {
        strip.tone.setModel(model);
        strip.tone.tune(enabled ? m_captureSetting.fx.input_preamp : MaximusPreampTuning{});
        strip.tone.configure(enabled ? m_captureSetting.input_gain_db : 0, enabled ? m_captureSetting.input_pitch : 0);
        strip.fx.configure(enabled ? m_captureSetting.fx : MaximusEffectRack{}, true);
        if (!useEq && strip.eq.target.enabled) strip.eq = {}; // Never replay an old EQ tail.
    }
    // All strips get the same settings at the same time, so the first one decides.
    maximus_dsp::ChannelStrip& lead = m_captureStrips.front();
    const auto idle = [&] { return !useEq && !lead.tone.active() && !lead.fx.active(); };
    auto bypass = [&](UINT32 count) {
        if (out != in) {
            const size_t bytes = static_cast<size_t>(count) * m_channels * sizeof(float);
            if (silent) std::memset(out, 0, bytes);
            else std::memcpy(out, in, bytes);
        }
    };
    if (idle()) {
        bypass(frames);
        return silent ? BUFFER_SILENT : BUFFER_VALID;
    }

#if defined(_M_X64) || defined(_M_IX86)
    // Flush denormals to zero for this block: denormal numbers in the filter tails are very slow on the audio thread.
    // The previous floating point mode is restored at the end.
    const unsigned int csr = _mm_getcsr();
    _mm_setcsr(csr | 0x8040u); // FTZ + DAZ for biquad tails.
#endif
    if (useEq) {
        // The lead strip designs the filters once per block; the other strips copy its curve.
        lead.eq.update(m_captureSetting.eq, m_sampleRate);
        for (size_t i = 1; i < m_captureStrips.size(); ++i) m_captureStrips[i].eq.follow(lead.eq);
    }
    bool outputSilent = silent;
    for (UINT32 i = 0; i < frames; ++i) {
        if (idle()) {
            bypass(frames - i);
            break;
        }
        // Each pair reads both channels before writing, so in-place processing (in == out) is safe.
        for (UINT32 p = 0; p < m_capturePairCount; ++p) {
            const maximus_dsp::ChannelPair pair = m_capturePairs[p];
            double l = silent ? 0.0 : in[pair.left];
            double r = silent ? 0.0 : in[pair.right];
            // A non-finite sample would stay in the filter state for good, so it is replaced by silence.
            if (!std::isfinite(l)) l = 0.0;
            if (!std::isfinite(r)) r = 0.0;
            maximus_dsp::ChannelStrip& strip = m_captureStrips[p];
            strip.tone.process(l, r);
            strip.fx.process(l, r);
            if (useEq) strip.eq.process(l, r);
            out[pair.left] = static_cast<float>(l);
            if (pair.right != pair.left) out[pair.right] = static_cast<float>(r);
        }
        for (UINT32 c = 0; outputSilent && c < m_channels; ++c) outputSilent = out[c] == 0.0f;
        if (!silent) in += m_channels; // BUFFER_SILENT does not guarantee readable input data.
        out += m_channels;
    }
#if defined(_M_X64) || defined(_M_IX86)
    _mm_setcsr(csr);
#endif
    return outputSilent ? BUFFER_SILENT : BUFFER_VALID;
}

// The engine always runs (warm state, no click on re-enable); the "wet" gain selects between its
// output and the original signal. A stable gain gives an exact copy of one or the other.
void CMaximusAPO::ProcessRender(const float* in, float* out, UINT32 frames) noexcept {
    const size_t channels = m_channels;
    for (UINT32 offset = 0; offset < frames;) {
        const UINT32 count = (frames - offset < m_scratchFrames) ? frames - offset : m_scratchFrames;
        // Work in chunks that fit the scratch buffer, whose size was fixed in LockForProcess.
        const float* src = in + static_cast<size_t>(offset) * channels;
        float*       dst = out + static_cast<size_t>(offset) * channels;
        const size_t samples = static_cast<size_t>(count) * channels;
        maximus_process_f32(m_engine, src, m_scratch, count);
        if (m_wetGain == m_wetTarget) {
            if (m_wetGain > 0.5f)  std::memcpy(dst, m_scratch, samples * sizeof(float));
            else if (dst != src)   std::memcpy(dst, src, samples * sizeof(float));
        } else {
            for (size_t i = 0; i < samples; i += channels) {
                m_wetGain = (m_wetGain < m_wetTarget) ? std::min(m_wetTarget, m_wetGain + m_fadeStep)
                                                      : std::max(m_wetTarget, m_wetGain - m_fadeStep);
                for (size_t c = i; c < i + channels; ++c) {
                    const float dry = src[c];
                    dst[c] = dry + m_wetGain * (m_scratch[c] - dry);
                }
            }
        }
        offset += count;
    }
}

APO_BUFFER_FLAGS CMaximusAPO::ProcessRenderTail(float* out, UINT32 frames) noexcept {
    const size_t bytes = static_cast<size_t>(frames) * m_channels * sizeof(float);
    std::memset(out, 0, bytes);
    if (m_idle || (m_wetGain == 0.0f && m_wetTarget == 0.0f)) return BUFFER_SILENT;
    ProcessRender(out, out, frames);
    float peak = 0.0f;
    const size_t samples = static_cast<size_t>(frames) * m_channels;
    for (size_t i = 0; i < samples; ++i) peak = std::max(peak, std::abs(out[i]));
    if (peak > 1e-6f) {
        m_silentFrames = 0;
        return BUFFER_VALID;
    }
    m_silentFrames = std::min(m_silentFrames + frames, m_tailFrames);
    if (m_silentFrames < m_tailFrames) return BUFFER_VALID;
    m_idle = true;
    std::memset(out, 0, bytes);
    return BUFFER_SILENT;
}

STDMETHODIMP_(void) CMaximusAPO::APOProcess(
    UINT32 /*u32NumInputConnections*/,
    APO_CONNECTION_PROPERTY** ppInputConnections,
    UINT32 /*u32NumOutputConnections*/,
    APO_CONNECTION_PROPERTY** ppOutputConnections)
{
    const UINT32 frames = ppInputConnections[0]->u32ValidFrameCount;
    const float* inBuf  = reinterpret_cast<const float*>(ppInputConnections[0]->pBuffer);
    float*       outBuf = reinterpret_cast<float*>(ppOutputConnections[0]->pBuffer);
    const bool   silent = ppInputConnections[0]->u32BufferFlags == BUFFER_SILENT;

    if (m_capture && (!frames || ppInputConnections[0]->u32BufferFlags == BUFFER_INVALID)) {
        ppOutputConnections[0]->u32BufferFlags = ppInputConnections[0]->u32BufferFlags;
        ppOutputConnections[0]->u32ValidFrameCount = 0;
        return;
    }
    if (m_capture && !m_captureStrips.empty()) {
        ppOutputConnections[0]->u32BufferFlags = ProcessCapture(inBuf, outBuf, frames, silent);
    } else if (m_engine && frames > 0) {
        const uint32_t control = m_control.packed.load(std::memory_order_acquire);
        MaximusSoundSettings sound;
        if (g_sound.Read(m_soundRevision, sound)) maximus_set_sound_settings(m_engine, &sound);
        MaximusRoom room;
        if (g_room.Read(m_roomRevision, room)) maximus_set_room(m_engine, &room);
        MaximusRoomLayout roomLayout;
        if (g_roomLayout.Read(m_roomLayoutRevision, roomLayout)) maximus_set_room_layout(m_engine, &roomLayout);
        MaximusParametricEq peq;
        if (g_peq.Read(m_peqRevision, peq)) maximus_set_parametric_eq(m_engine, &peq);
        MaximusOutputOptions output;
        if (g_output.Read(m_outputRevision, output)) maximus_set_output_options(m_engine, &output);
        if (control != m_appliedControl) {
            maximus_set_preamp_model(m_engine, maximus_settings::OutputPreamp(MaximusApoControl::Preamps(control)));
            if ((control ^ m_appliedControl) & (127u << 17)) {
                float yaw, pitch;
                SceneAngles(control, yaw, pitch);
                maximus_set_head_pose(m_engine, yaw, pitch, 0.12f);
            }
            if ((control ^ m_appliedControl) & 0x0FFFu) {
                maximus_set_mode(m_engine, static_cast<MaximusOutputMode>(control & 0xFFu),
                                 static_cast<MaximusContentProfile>(MaximusApoControl::Profile(control)));
            }
            m_wetTarget = (control & MaximusApoControl::kEnabled) ? 1.0f : 0.0f;
            maximus_set_spatial(m_engine, (control & MaximusApoControl::kSpatial) != 0);
            m_appliedControl = control;
        }
        if (silent) {
            ppOutputConnections[0]->u32BufferFlags = ProcessRenderTail(outBuf, frames);
        } else {
            m_idle = false;
            m_silentFrames = 0;
            ProcessRender(inBuf, outBuf, frames);
            ppOutputConnections[0]->u32BufferFlags = BUFFER_VALID;
        }
    } else {
        if (outBuf != inBuf) {
            const size_t bytes = static_cast<size_t>(frames) * m_channels * sizeof(float);
            if (silent) std::memset(outBuf, 0, bytes);
            else        std::memcpy(outBuf, inBuf, bytes);
        }
        ppOutputConnections[0]->u32BufferFlags = silent ? BUFFER_SILENT : BUFFER_VALID;
    }
    ppOutputConnections[0]->u32ValidFrameCount = frames;
}
#pragma AVRT_CODE_END

// Active effects list, recomputed on every call. The event handed over by Windows (duplicated, sysvad model)
// replaces the previous one; RefreshControlLocked signals it when a setting changes the list.
STDMETHODIMP CMaximusAPO::GetEffectsList(LPGUID* ppEffectsIds, UINT* pcEffects, HANDLE Event) {
    if (!ppEffectsIds || !pcEffects) return E_POINTER;
    *ppEffectsIds = nullptr;
    *pcEffects = 0;
    HANDLE duplicate = nullptr;
    if (Event && !DuplicateHandle(GetCurrentProcess(), Event, GetCurrentProcess(), &duplicate, EVENT_MODIFY_STATE,
                                  FALSE, 0)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    AcquireSRWLockExclusive(&g_settingsLock);
    const HANDLE previous = m_control.effectsChanged;
    m_control.effectsChanged = duplicate;
    const uint32_t bits = m_control.effects = EffectBitsLocked(m_control);
    ReleaseSRWLockExclusive(&g_settingsLock);
    if (previous) CloseHandle(previous);

    const GUID types[] = {AUDIO_EFFECT_TYPE_EQUALIZER, AUDIO_EFFECT_TYPE_VIRTUAL_HEADPHONES,
                          AUDIO_EFFECT_TYPE_VIRTUAL_SURROUND, AUDIO_EFFECT_TYPE_ENVIRONMENTAL_EFFECTS,
                          AUDIO_EFFECT_TYPE_DYNAMIC_RANGE_COMPRESSION};
    const UINT count = static_cast<UINT>(std::popcount(bits));
    ApoTrace(L"%p GetEffectsList: %u effect(s) (0x%02X)%s", static_cast<void*>(this), count, bits,
             Event ? L", notification active" : L"");
    if (!count) return S_OK;
    auto* list = static_cast<LPGUID>(CoTaskMemAlloc(count * sizeof(GUID)));
    if (!list) return E_OUTOFMEMORY;
    UINT used = 0;
    for (UINT i = 0; i < std::size(types); ++i) {
        if (bits & (1u << i)) list[used++] = types[i];
    }
    *ppEffectsIds = list;
    *pcEffects = used;
    return S_OK;
}

STDMETHODIMP CMaximusAPO::GetLatency(HNSTIME* pTime) {
    if (!pTime) return E_POINTER;
    *pTime = m_latency.load(std::memory_order_relaxed);
    return S_OK;
}

class CMaximusAPOFactory final : public IClassFactory {
public:
    explicit CMaximusAPOFactory(const CRegAPOProperties<1>& properties) : properties_(properties) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown* pOuter, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        wchar_t iid[64]{};
        StringFromGUID2(riid, iid, static_cast<int>(std::size(iid)));
        // COM rule: an aggregated object can only be requested through its (inner) IUnknown.
        if (pOuter && riid != __uuidof(IUnknown)) {
            ApoTrace(L"CreateInstance outer=%p %s -> CLASS_E_NOAGGREGATION", static_cast<void*>(pOuter), iid);
            return CLASS_E_NOAGGREGATION;
        }
        auto* apo = new (std::nothrow) CMaximusAPO(pOuter, properties_);
        if (!apo) return E_OUTOFMEMORY;
        IUnknown* inner = apo->NonDelegatingUnknown();
        const HRESULT hr = inner->QueryInterface(riid, ppv);
        inner->Release();
        ApoTrace(L"CreateInstance outer=%p %s -> 0x%08lX", static_cast<void*>(pOuter), iid,
                 static_cast<unsigned long>(hr));
        return hr;
    }
    STDMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) g_serverLocks.fetch_add(1, std::memory_order_relaxed);
        else       g_serverLocks.fetch_sub(1, std::memory_order_relaxed);
        return S_OK;
    }
private:
    const CRegAPOProperties<1>& properties_;
};

static CMaximusAPOFactory g_factory(CMaximusAPO::sm_RegProperties);
static CMaximusAPOFactory g_renderFactory(renderPackProperties);
static CMaximusAPOFactory g_captureFactory(capturePackProperties);

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    auto* factory = rclsid == CLSID_MaximusAPO ? &g_factory : rclsid == maximus_pack::renderApo ? &g_renderFactory :
                    rclsid == maximus_pack::captureApo ? &g_captureFactory : nullptr;
    const HRESULT hr = factory ? factory->QueryInterface(riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;
    ApoTrace(L"DllGetClassObject process %lu -> 0x%08lX", GetCurrentProcessId(), static_cast<unsigned long>(hr));
    return hr;
}

STDAPI DllCanUnloadNow() {
    return (g_serverLocks.load(std::memory_order_acquire) == 0) ? S_OK : S_FALSE;
}

// regsvr32 (administrator): registers the COM server (HKLM\SOFTWARE\Classes\CLSID) and the APO
// (HKLM\SOFTWARE\Classes\AudioEngine\AudioProcessingObjects). Binding to a device is done by the effect pack
// (driver\MaximusAudioEffects.inx), installed with MaximusAudio.ps1 InstallEffectPack.
static std::wstring ClsidKeyPath() {
    wchar_t clsid[64]{};
    StringFromGUID2(CLSID_MaximusAPO, clsid, static_cast<int>(sizeof(clsid) / sizeof(clsid[0])));
    return std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + clsid;
}

static HRESULT SetRegString(const std::wstring& subKey, const wchar_t* name, const wchar_t* value) {
    const DWORD cb = static_cast<DWORD>((std::wcslen(value) + 1) * sizeof(wchar_t));
    return HRESULT_FROM_WIN32(RegSetKeyValueW(HKEY_LOCAL_MACHINE, subKey.c_str(), name, REG_SZ, value, cb));
}

STDAPI DllRegisterServer() {
    // DllMain is provided by the static engine, so the module is found through a local address.
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&DllGetClassObject), &module)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    wchar_t path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(module, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);

    const std::wstring clsidKey = ClsidKeyPath();
    HRESULT hr = SetRegString(clsidKey, nullptr, CMaximusAPO::sm_RegProperties.m_Properties.szFriendlyName);
    if (SUCCEEDED(hr)) hr = SetRegString(clsidKey + L"\\InprocServer32", nullptr, path);
    if (SUCCEEDED(hr)) hr = SetRegString(clsidKey + L"\\InprocServer32", L"ThreadingModel", L"Both");
    if (SUCCEEDED(hr)) hr = RegisterAPO(CMaximusAPO::sm_RegProperties);
    if (FAILED(hr)) {
        UnregisterAPO(CLSID_MaximusAPO);
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsidKey.c_str());
    }
    return hr;
}

STDAPI DllUnregisterServer() {
    const HRESULT unregisterHr = UnregisterAPO(CLSID_MaximusAPO);
    const LSTATUS st = RegDeleteTreeW(HKEY_LOCAL_MACHINE, ClsidKeyPath().c_str());
    if (FAILED(unregisterHr)) return unregisterHr;
    return (st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND) ? S_OK : HRESULT_FROM_WIN32(st);
}