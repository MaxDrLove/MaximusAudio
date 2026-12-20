// COM-level test of the built APO (MaximusAPO.dll), loaded and driven the way audiodg does it: through the exported
// DllGetClassObject, with no audio device and no Windows audio engine. The engine side (IMMDevice, IMMDeviceCollection,
// IPropertyStore, IAudioMediaType) is played by the small fake objects below.
// It covers: COM aggregation and reference counting, the settings channel (registry values read by the DLL watcher
// thread and applied on the fly), bit-exact bypass, speaker layouts, capture (mic) processing, the effects list
// reported to Windows, the silent tail, the output options, and the effect pack CLSIDs declared in the INF.
// Run: maximus_apo_com_test <MaximusAPO.dll> <MaximusAudioEffects.inf> (CTest name maximus_apo_com_aggregation, which
// passes the freshly built DLL and the driver INF). Exit code: 0 = every check passed, 1 = a check failed, 2 = the
// test could not start (usage, registry redirection, LoadLibrary, missing COM exports).
// Isolation: HKLM is redirected for the whole process, before the DLL is loaded, to a scratch key of HKCU named after
// the process id and deleted at the end; the real audio settings are never read or written.
#define NOMINMAX
#include <windows.h>
#include <setupapi.h>
#include <initguid.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <audioenginebaseapo.h>
#include "MaximusSettings.h"
#include "EffectPack.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace {
// Class id of the APO under test. The endpoint identity can reach the APO as a property of its FxProperties store:
// kFxEndpointKey carries the endpoint id string, and the property number 2 of the same format marks a capture endpoint.
// {7D4A3F21-9B8E-4E2A-B41C-6E9F01A2C301}
constexpr CLSID kClsid = {0x7d4a3f21, 0x9b8e, 0x4e2a, {0xb4, 0x1c, 0x6e, 0x9f, 0x01, 0xa2, 0xc3, 0x01}};
constexpr PROPERTYKEY kFxEndpointKey = {kClsid, 1};
// Prefix of the scratch registry key (the process id is appended).
constexpr wchar_t kTestRoot[] = L"Software\\MaximusAudioTest";
// One processing block: 480 frames = 10 ms at 48 kHz, the usual audio engine period.
constexpr UINT32 kFrames = 480;

int g_failures = 0;

// Prints one line per check and counts the failures; the exit code of the test derives from g_failures.
void Check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "OK" : "FAIL", what);
    if (!ok) ++g_failures;
}

// Copy in COM task memory: strings returned through COM interfaces are freed by the caller with CoTaskMemFree.
LPWSTR CoTaskCopy(const wchar_t* text) {
    const size_t bytes = (std::wcslen(text) + 1) * sizeof(wchar_t);
    auto* copy = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
    if (copy) std::memcpy(copy, text, bytes);
    return copy;
}

// Base of the fake system objects: they live on the stack of the test, so the reference count is fixed and never
// reaches zero (AddRef returns 2, Release returns 1) and nothing is ever deleted behind the APO back.
template <class Interface>
class StackObject : public Interface {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = (riid == __uuidof(IUnknown) || riid == __uuidof(Interface)) ? static_cast<Interface*>(this) : nullptr;
        return *ppv ? S_OK : E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
};

// Fake property store with one string property (the endpoint id under the given key). With capture it also exposes
// property 2 of the FxProperties format set to 1: the marker of a capture endpoint when no device collection is given.
class StringStore final : public StackObject<IPropertyStore> {
public:
    StringStore(const PROPERTYKEY& key, const wchar_t* value, bool capture = false)
        : m_key(key), m_value(value), m_capture(capture) {}
    STDMETHODIMP GetCount(DWORD* count) override { *count = 1 + m_capture; return S_OK; }
    STDMETHODIMP GetAt(DWORD index, PROPERTYKEY* key) override {
        if (index == 1 && m_capture) { *key = {kClsid, 2}; return S_OK; }
        if (index) return E_INVALIDARG;
        *key = m_key;
        return S_OK;
    }
    STDMETHODIMP GetValue(REFPROPERTYKEY key, PROPVARIANT* value) override {
        PropVariantInit(value);
        if (m_capture && key.fmtid == kClsid && key.pid == 2) {
            value->vt = VT_UI4;
            value->ulVal = 1;
            return S_OK;
        }
        if (key.fmtid != m_key.fmtid || key.pid != m_key.pid) return S_OK;
        value->pwszVal = CoTaskCopy(m_value);
        if (!value->pwszVal) return E_OUTOFMEMORY;
        value->vt = VT_LPWSTR;
        return S_OK;
    }
    STDMETHODIMP SetValue(REFPROPERTYKEY, REFPROPVARIANT) override { return STG_E_ACCESSDENIED; }
    STDMETHODIMP Commit() override { return S_OK; }
private:
    PROPERTYKEY    m_key;
    const wchar_t* m_value;
    bool           m_capture;
};

// Fake active endpoint: only GetId, GetState and IMMEndpoint (the data flow, render by default) are implemented, which
// is all the APO uses to learn which output or mic it runs on.
class Device final : public StackObject<IMMDevice> {
public:
    explicit Device(const wchar_t* id, EDataFlow flow = eRender) : m_id(id), m_endpoint(flow) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid != __uuidof(IMMEndpoint)) return StackObject<IMMDevice>::QueryInterface(riid, ppv);
        *ppv = static_cast<IMMEndpoint*>(&m_endpoint);
        return S_OK;
    }
    STDMETHODIMP Activate(REFIID, DWORD, PROPVARIANT*, void** ppv) override {
        if (ppv) *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP OpenPropertyStore(DWORD, IPropertyStore** store) override {
        if (store) *store = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP GetId(LPWSTR* id) override {
        *id = CoTaskCopy(m_id);
        return *id ? S_OK : E_OUTOFMEMORY;
    }
    STDMETHODIMP GetState(DWORD* state) override { *state = DEVICE_STATE_ACTIVE; return S_OK; }
private:
    const wchar_t* m_id;
    struct Flow final : StackObject<IMMEndpoint> {
        explicit Flow(EDataFlow value) : flow(value) {}
        STDMETHODIMP GetDataFlow(EDataFlow* result) override { *result = flow; return S_OK; }
        EDataFlow flow;
    } m_endpoint;
};

// Fake collection of one endpoint, as handed to the APO in its initialization structure (pDeviceCollection).
class Devices final : public StackObject<IMMDeviceCollection> {
public:
    explicit Devices(IMMDevice* endpoint) : m_endpoint(endpoint) {}
    STDMETHODIMP GetCount(UINT* count) override { *count = 1; return S_OK; }
    STDMETHODIMP Item(UINT index, IMMDevice** device) override {
        if (index) return E_INVALIDARG;
        *device = m_endpoint;
        return S_OK;
    }
private:
    IMMDevice* m_endpoint;
};

// Fake stream format: 48 kHz, 32 bit IEEE float, the given channel count and speaker mask (mono and stereo masks are
// filled in when the mask is 0). The APO is locked with it, so it is the format the whole test processes.
class MediaType final : public IAudioMediaType {
public:
    explicit MediaType(WORD channels, DWORD mask) {
        m_fmt.guidFormatType = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        m_fmt.dwSamplesPerFrame = channels;
        m_fmt.dwBytesPerSampleContainer = 4;
        m_fmt.dwValidBitsPerSample = 32;
        m_fmt.fFramesPerSecond = 48000.0f;
        m_fmt.dwChannelMask = mask ? mask : channels == 1 ? KSAUDIO_SPEAKER_MONO : channels == 2 ? KSAUDIO_SPEAKER_STEREO : 0;
        m_wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        m_wfx.Format.nChannels = channels;
        m_wfx.Format.nSamplesPerSec = 48000;
        m_wfx.Format.wBitsPerSample = 32;
        m_wfx.Format.nBlockAlign = channels * 4;
        m_wfx.Format.nAvgBytesPerSec = 48000 * m_wfx.Format.nBlockAlign;
        m_wfx.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        m_wfx.Samples.wValidBitsPerSample = 32;
        m_wfx.dwChannelMask = m_fmt.dwChannelMask;
        m_wfx.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    }
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioMediaType)) ? this : nullptr;
        if (!*ppv) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG refs = --m_ref;
        if (!refs) delete this;
        return refs;
    }
    STDMETHODIMP IsCompressedFormat(BOOL* compressed) override { *compressed = FALSE; return S_OK; }
    STDMETHODIMP IsEqual(IAudioMediaType* other, DWORD* flags) override {
        UNCOMPRESSEDAUDIOFORMAT format{};
        other->GetUncompressedAudioFormat(&format);
        *flags = 0;
        if (format.guidFormatType == m_fmt.guidFormatType) *flags |= AUDIOMEDIATYPE_EQUAL_FORMAT_TYPES;
        if (std::memcmp(&format, &m_fmt, sizeof(format)) == 0) {
            *flags |= AUDIOMEDIATYPE_EQUAL_FORMAT_DATA | AUDIOMEDIATYPE_EQUAL_FORMAT_USER_DATA;
        }
        return S_OK;
    }
    const WAVEFORMATEX* STDMETHODCALLTYPE GetAudioFormat() override { return &m_wfx.Format; }
    STDMETHODIMP GetUncompressedAudioFormat(UNCOMPRESSEDAUDIOFORMAT* format) override {
        *format = m_fmt;
        return S_OK;
    }
private:
    std::atomic<ULONG>      m_ref{1};
    UNCOMPRESSEDAUDIOFORMAT m_fmt{};
    WAVEFORMATEXTENSIBLE    m_wfx{};
};

// One APO stream as the audio engine sees it: creates the object from the class factory, initializes it (as
// SystemEffects2, with the optional endpoint, effects and device collection) and locks it for processing with blocks
// of kFrames frames, in place or with separate input and output buffers. If any step fails Ready() stays false.
class TestStream {
public:
    TestStream(IClassFactory* factory, IMMDeviceCollection* devices, IPropertyStore* endpoint,
               IPropertyStore* effects, WORD channels = 2, bool inPlace = true, CLSID clsid = kClsid, DWORD mask = 0)
        : m_buffer(kFrames * channels), m_output(inPlace ? 0 : m_buffer.size()) {
        if (FAILED(factory->CreateInstance(nullptr, __uuidof(IAudioProcessingObject),
                                           reinterpret_cast<void**>(&m_apo)))) {
            return;
        }
        APOInitSystemEffects2 init{};
        init.APOInit = {sizeof(init), clsid};
        init.pAPOEndpointProperties = endpoint;
        init.pAPOSystemEffectsProperties = effects;
        init.pDeviceCollection = devices;
        init.AudioProcessingMode = AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        if (FAILED(m_apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init))) ||
            FAILED(m_apo->QueryInterface(__uuidof(IAudioProcessingObjectConfiguration),
                                         reinterpret_cast<void**>(&m_config))) ||
            FAILED(m_apo->QueryInterface(__uuidof(IAudioProcessingObjectRT), reinterpret_cast<void**>(&m_rt)))) {
            return;
        }
        m_type = new MediaType(channels, mask);
        APO_CONNECTION_DESCRIPTOR in{APO_CONNECTION_BUFFER_TYPE_EXTERNAL, reinterpret_cast<UINT_PTR>(m_buffer.data()),
                                     kFrames, m_type, APO_CONNECTION_DESCRIPTOR_SIGNATURE};
        APO_CONNECTION_DESCRIPTOR out = in;
        if (!inPlace) out.pBuffer = reinterpret_cast<UINT_PTR>(m_output.data());
        APO_CONNECTION_DESCRIPTOR* inputs = &in;
        APO_CONNECTION_DESCRIPTOR* outputs = &out;
        m_locked = SUCCEEDED(m_config->LockForProcess(1, &inputs, 1, &outputs));
    }
    ~TestStream() {
        if (m_locked) m_config->UnlockForProcess();
        if (m_type) m_type->Release();
        if (m_rt) m_rt->Release();
        if (m_config) m_config->Release();
        if (m_apo) m_apo->Release();
    }
    bool Ready() const { return m_locked; }
    // Latency reported by the APO in 100 ns units, or -1 when the call fails.
    HNSTIME Latency() {
        HNSTIME time = -1;
        return m_apo && SUCCEEDED(m_apo->GetLatency(&time)) ? time : -1;
    }
    // List handed back to Windows; the optional event is kept by the APO for later changes.
    bool Effects(std::vector<GUID>& list, HANDLE changed = nullptr) {
        IAudioSystemEffects2* effects = nullptr;
        if (!m_apo || FAILED(m_apo->QueryInterface(__uuidof(IAudioSystemEffects2), reinterpret_cast<void**>(&effects))))
            return false;
        LPGUID ids = nullptr;
        UINT count = 0;
        const HRESULT hr = effects->GetEffectsList(&ids, &count, changed);
        effects->Release();
        const bool ok = SUCCEEDED(hr) && (count == 0) == (ids == nullptr);
        if (ok) list.assign(ids, ids + count);
        CoTaskMemFree(ids);
        return ok;
    }

    // Runs one block through APOProcess and returns the output buffer flags (BUFFER_INVALID when the contract is
    // broken). With separate buffers the output is pre-filled with 77 to catch unwritten samples, and the input
    // buffer must come back unmodified; the frame count must always be kFrames.
    APO_BUFFER_FLAGS Run(const std::vector<float>& input, std::vector<float>& result, bool silent = false) {
        std::copy(input.begin(), input.end(), m_buffer.begin());
        auto& dst = m_output.empty() ? m_buffer : m_output;
        std::fill(m_output.begin(), m_output.end(), 77.0f);
        APO_CONNECTION_PROPERTY in{reinterpret_cast<UINT_PTR>(m_buffer.data()), kFrames, silent ? BUFFER_SILENT : BUFFER_VALID,
                                   APO_CONNECTION_PROPERTY_SIGNATURE};
        APO_CONNECTION_PROPERTY out{reinterpret_cast<UINT_PTR>(dst.data()), 0, BUFFER_INVALID,
                                    APO_CONNECTION_PROPERTY_SIGNATURE};
        APO_CONNECTION_PROPERTY* inputs = &in;
        APO_CONNECTION_PROPERTY* outputs = &out;
        m_rt->APOProcess(1, &inputs, 1, &outputs);
        if (out.u32ValidFrameCount != kFrames || (!m_output.empty() &&
            std::memcmp(m_buffer.data(), input.data(), input.size() * sizeof(float)))) return BUFFER_INVALID;
        result = dst;
        return out.u32BufferFlags;
    }
    // Sends one block of a continuous test tone (the phase carries over between calls) and classifies the result:
    // 1 = output bit-identical to the input (bypass), 0 = signal processed, -1 = invalid buffer or a non finite sample.
    int Process() {
        std::vector<float> input(m_buffer.size()), result;
        const size_t channels = input.size() / kFrames;
        for (UINT32 i = 0; i < kFrames; ++i, m_phase += 0.0575f) {
            input[channels * i] = 0.25f * std::sin(m_phase);
            if (channels == 2) input[2 * i + 1] = 0.125f * std::sin(1.5f * m_phase);
        }
        if (Run(input, result) != BUFFER_VALID) return -1;
        for (float x : result) if (!std::isfinite(x)) return -1;
        return !std::memcmp(result.data(), input.data(), input.size() * sizeof(float));
    }
    // True when the given number of consecutive blocks all give the expected Process result.
    bool Stays(int expected, int blocks = 10) {
        for (int b = 0; b < blocks; ++b) {
            if (Process() != expected) return false;
        }
        return true;
    }
    // Polls until Process gives the expected result (3 s is a safety limit, a change normally shows within a few ms);
    // false at once if the output turns invalid.
    // The DLL's watcher thread applies registry changes with a delay.
    bool WaitFor(int expected, DWORD timeoutMs = 3000) {
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        for (;;) {
            const int result = Process();
            if (result == expected) return true;
            if (result < 0 || GetTickCount64() > deadline) return false;
            Sleep(10);
        }
    }

private:
    IAudioProcessingObject*              m_apo{nullptr};
    IAudioProcessingObjectConfiguration* m_config{nullptr};
    IAudioProcessingObjectRT*            m_rt{nullptr};
    MediaType*                           m_type{nullptr};
    std::vector<float>                   m_buffer, m_output;
    float                                m_phase{0.0f};
    bool                                 m_locked{false};
};

// Writes the REG_MULTI_SZ list of disabled endpoints (the per-output power switch of the studio) that the DLL watches.
bool WriteDisabled(HKEY settings, std::initializer_list<const wchar_t*> endpoints) {
    std::wstring list;
    for (const wchar_t* endpoint : endpoints) {
        list += endpoint;
        list.push_back(L'\0');
    }
    list.push_back(L'\0');
    return RegSetValueExW(settings, maximus_settings::kDisabledEndpointsValue, 0, REG_MULTI_SZ,
                          reinterpret_cast<const BYTE*>(list.data()),
                          static_cast<DWORD>(list.size() * sizeof(wchar_t))) == ERROR_SUCCESS;
}

// Settings channel between the studio and the APO: a disabled output is a bit-exact bypass, and changes written to the
// registry reach a stream that is already running (enable, disable, 3D scene). Also pins down every way the APO can
// learn its endpoint id (the device collection, the endpoint properties, the effects properties) and that the id
// comparison ignores letter case and that the render data flow wins over a capture marker.
void TestSettingsChannel(IClassFactory* factory, HKEY settings) {
    Device deviceA(L"{0.0.0.00000000}.{AAAAAAAA-0000-4000-8000-00000000000A}");
    Devices devicesA(&deviceA);
    Check(WriteDisabled(settings, {L"{aaaaaaaa-0000-4000-8000-00000000000a}"}), "Registry: output A disabled");
    {
        TestStream a(factory, &devicesA, nullptr, nullptr);
        Check(a.Ready(), "Output A: Initialize (SystemEffects2) + stereo LockForProcess");
        if (a.Ready()) {
            Check(a.Stays(1), "Output A disabled: signal intact, bit for bit");
            Check(RegDeleteValueW(settings, maximus_settings::kDisabledEndpointsValue) == ERROR_SUCCESS && a.WaitFor(0),
                  "Output A re-enabled on the fly: signal processed");
            // Scene azimuth 3 must put most of the energy on the left, 9 on the right (4 times more energy on one
            // side), within 150 blocks of 5 ms: proof that a registry write reaches the running stream.
            auto turns = [&](int az, bool left) {
                const DWORD scene = maximus_settings::SceneCode(az, 4);
                if (RegSetValueExW(settings, maximus_settings::kSceneValue, 0, REG_DWORD,
                                   reinterpret_cast<const BYTE*>(&scene), sizeof(scene))) return false;
                std::vector<float> input(2 * kFrames), output;
                for (unsigned n = 0; n < kFrames; ++n)
                    input[2*n] = input[2*n+1] = static_cast<float>(.025 * std::sin(n * 0.3926990817));
                for (int block = 0; block < 150; ++block) {
                    if (a.Run(input, output) != BUFFER_VALID) return false;
                    double l = 0, r = 0;
                    for (unsigned n = 0; n < kFrames; ++n) {
                        l += output[2*n] * output[2*n];
                        r += output[2*n+1] * output[2*n+1];
                    }
                    if (left ? l > 4*r : r > 4*l) return true;
                    Sleep(5);
                }
                return false;
            };
            Check(turns(3, true) && turns(9, false), "Registry 3D scene: left/right swap on the same stream");
            RegDeleteValueW(settings, maximus_settings::kSceneValue);
            Check(WriteDisabled(settings, {L"{AAAAAAAA-0000-4000-8000-00000000000A}"}) && a.WaitFor(1) && a.Stays(1),
                  "Output A disabled on the fly: signal intact after the fade");
        }
    }

    StringStore endpointB(PKEY_AudioEndpoint_GUID, L"{bbbbbbbb-0000-4000-8000-00000000000b}");
    StringStore effectsC(kFxEndpointKey, L"{CCCCCCCC-0000-4000-8000-00000000000C}");
    Device deviceD(L"{0.0.0.00000000}.{dddddddd-0000-4000-8000-00000000000d}");
    Devices devicesD(&deviceD);
    Check(WriteDisabled(settings, {L"{BBBBBBBB-0000-4000-8000-00000000000B}", L"{cccccccc-0000-4000-8000-00000000000c}"}),
          "Registry: outputs B and C disabled");
    {
        TestStream b(factory, nullptr, &endpointB, nullptr);
        Check(b.Ready() && b.Stays(1), "Output B (PKEY_AudioEndpoint_GUID) disabled: signal intact");
    }
    {
        TestStream c(factory, nullptr, nullptr, &effectsC);
        Check(c.Ready() && c.Stays(1), "Output C (FxProperties) disabled: signal intact");
    }
    {
        StringStore marker(kFxEndpointKey, L"{cccccccc-0000-4000-8000-00000000000c}", true);
        TestStream d(factory, &devicesD, nullptr, &marker);
        Check(d.Ready() && d.Stays(0, 3), "Output D: GetDataFlow(eRender) takes priority over the capture marker");
    }
}

// Small registry writers: the sound settings record, a DWORD setting, and the pair of preamp (tube) models, output
// first and mic second.
bool WriteSound(HKEY settings, const MaximusSoundSettings& sound) {
    return RegSetValueExW(settings, maximus_settings::kSoundValue, 0, REG_BINARY,
                          reinterpret_cast<const BYTE*>(&sound), sizeof(sound)) == ERROR_SUCCESS;
}

bool WriteSetting(HKEY settings, const wchar_t* name, DWORD value) {
    return RegSetValueExW(settings, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value)) == ERROR_SUCCESS;
}

bool WritePreamps(HKEY settings, MaximusPreampModel output, MaximusPreampModel input) {
    return WriteSetting(settings, maximus_settings::kPreampValue, maximus_settings::PreampPair(output, input));
}

// Amplitude of the third harmonic of a test sine whose period is 48 samples (a 16 sample period is the third
// harmonic), measured over one block by a single bin Fourier sum on the given channel.
double ThirdHarmonic(const std::vector<float>& output, WORD channels) {
    double re = 0, im = 0;
    for (UINT32 i = 0; i < kFrames; ++i) {
        const double phase = i * (6.28318530718 / 16.0);
        re += output[channels*i] * std::cos(phase);
        im += output[channels*i] * std::sin(phase);
    }
    return 2 * std::hypot(re, im) / kFrames;
}

// Tube preamps on the speaker output path. Stereo: the output tube adds a third harmonic (above 0.012 of full scale
// for a 0.45 sine, while the clean path stays below 0.0001) and the mic tube must not touch the output. Layouts other
// than stereo: every channel is processed on its own, with no spatial sound or crosstalk, and only the limiter
// lookahead delays the signal. The tube settings are published by the watcher thread, hence the retry loops.
void TestSpeakerLayouts(IClassFactory* factory, HKEY settings) {
    auto dry = maximus_eq::defaults;
    dry.ambience_percent = 0;
    Check(WriteSound(settings, dry) && WriteSetting(settings, maximus_settings::kOutputModeValue, MAXIMUS_OUTPUT_SPEAKERS) &&
          WriteSetting(settings, maximus_settings::kProfileValue, MAXIMUS_PROFILE_GOD) &&
          WritePreamps(settings, MAXIMUS_PREAMP_CLEAN, MAXIMUS_PREAMP_12AX7), "GOD speakers: tube on the mic only");
    {
        TestStream stereo(factory, nullptr, nullptr, nullptr);
        std::vector<float> signal(2*kFrames), output;
        for (UINT32 i = 0; i < kFrames; ++i)
            signal[2*i] = signal[2*i+1] = static_cast<float>(.45 * std::sin(i * (6.28318530718 / 48.0)));
        auto waitH3 = [&](bool colored) {
            if (!stereo.Ready()) return false;
            for (int block = 0; block < 150; ++block) {
                if (stereo.Run(signal, output) != BUFFER_VALID) return false;
                const double h3 = ThirdHarmonic(output, 2);
                if (block >= 10 && (colored ? h3 > .012 : h3 < .0001)) return true;
                Sleep(5);
            }
            return false;
        };
        Check(waitH3(false) && WritePreamps(settings, MAXIMUS_PREAMP_12AX7, MAXIMUS_PREAMP_CLEAN) && waitH3(true) &&
              WritePreamps(settings, MAXIMUS_PREAMP_CLEAN, MAXIMUS_PREAMP_12AX7) && waitH3(false),
              "Stereo: H3 appears with the output tube and disappears with the mic tube on the same stream");
        // 6V6 = 8: only the high bits of PreampModels distinguish it from the neutral tube.
        Check(WritePreamps(settings, MAXIMUS_PREAMP_6V6, MAXIMUS_PREAMP_CLEAN) && waitH3(true) &&
              WritePreamps(settings, MAXIMUS_PREAMP_CLEAN, MAXIMUS_PREAMP_6V6) && waitH3(false),
              "6V6 tube: high register bits applied to the right signal path");
    }
    Check(WriteSetting(settings, maximus_settings::kOutputModeValue, MAXIMUS_OUTPUT_BINAURAL) &&
          WriteSetting(settings, maximus_settings::kSceneValue, maximus_settings::SceneCode(9, 7)) &&
          WritePreamps(settings, MAXIMUS_PREAMP_12AX7, MAXIMUS_PREAMP_CLEAN), "Scene high on the right, tube on the output");
    // Non-stereo layouts: each channel goes through its pair (tube, effects, EQ) then the shared limiter,
    // with no spatial sound or cross-channel routing; only the limiter lookahead (65 frames) delays the signal.
    constexpr UINT32 delay = 65;
    constexpr DWORD top = SPEAKER_TOP_FRONT_LEFT | SPEAKER_TOP_FRONT_RIGHT | SPEAKER_TOP_BACK_LEFT | SPEAKER_TOP_BACK_RIGHT;
    for (DWORD mask : {DWORD(KSAUDIO_SPEAKER_MONO), DWORD(SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY),
                       DWORD(KSAUDIO_SPEAKER_5POINT1_SURROUND), DWORD(KSAUDIO_SPEAKER_7POINT1_SURROUND),
                       DWORD(KSAUDIO_SPEAKER_7POINT1_SURROUND | top)}) {
        const auto channels = static_cast<WORD>(std::popcount(mask));
        std::vector<float> signal(kFrames * channels), output;
        // Each impulse (amplitude 0.025 times the channel number plus one) must come out exactly 65 frames later, on its
        // own channel only, within 1 percent of its amplitude (tube gain), with silence before it; a plain delayed copy
        // would mean the tube was not applied yet.
        for (WORD c = 0; c < channels; ++c) signal[(10 + c * 3) * channels + c] = (c + 1) * .025f;
        std::printf("Speaker layout: mask=0x%lX, %u channel(s)\n", mask, static_cast<unsigned>(channels));
        // The tube is published by the watcher thread: build a new stream until the output stops being a plain delayed copy.
        bool ready = false, latency = false, placed = false, treated = false;
        for (int attempt = 0; attempt < 100 && !treated; ++attempt) {
            if (attempt) Sleep(30);
            TestStream speakers(factory, nullptr, nullptr, nullptr, channels, false, kClsid, mask);
            ready = speakers.Ready() && speakers.Run(signal, output) == BUFFER_VALID;
            if (!ready) break;
            latency = speakers.Latency() == 13541;
            placed = true;
            for (WORD c = 0; c < channels; ++c) {
                const UINT32 at = 10 + c * 3 + delay;
                const float x = signal[(at - delay) * channels + c];
                for (UINT32 i = 0; i < kFrames; ++i) {
                    const float y = output[i * channels + c];
                    if (i < at) placed = placed && y == 0.0f;
                    if (i == at) placed = placed && std::abs(y - x) < .01f * x;
                    treated = treated || y != (i >= delay ? signal[(i - delay) * channels + c] : 0.0f);
                }
            }
        }
        Check(ready && latency, "Non-stereo: stream ready, GetLatency = 65 frames (13541 x 100 ns)");
        Check(placed && treated,
              "Non-stereo: each impulse processed by the tube on its own channel, 65 frames later, without crosstalk");
    }
}

// Microphone (capture) path for mono and stereo, with shared and with separate buffers, the endpoint being recognized
// by the device collection or by the capture marker respectively. Pins down: bit-exact bypass (negative zero, denormals
// and NaN payloads untouched), silence flag, the 16-band EQ (+12 dB at 2 kHz measured as a gain of 3.9 to 4.1, unity
// within 3 percent out of band), no crosstalk between channels, the input gain independent of the output settings,
// the mic tube, the optional 10 ms mic latency, pitch shifting, and exact return to bypass after each change.
void TestCapture(IClassFactory* factory, HKEY settings) {
    Device mic(L"{0.0.1.00000000}.{eeeeeeee-0000-4000-8000-00000000000e}", eCapture);
    Devices devices(&mic);
    StringStore marker(kFxEndpointKey, L"{ffffffff-0000-4000-8000-00000000000f}", true);
    for (WORD channels : {WORD(1), WORD(2)}) for (bool inPlace : {false, true}) {
        std::printf("Capture %u channel(s), %s buffers\n", static_cast<unsigned>(channels),
                    inPlace ? "shared" : "separate");
        // Output gain and output pitch are set on purpose: they belong to the render path and must leave the mic alone.
        auto sound = maximus_eq::defaults;
        sound.output_gain_db = 12;
        sound.output_pitch = -12;
        Check(WriteSound(settings, sound), "Local test registry: EQ disabled");
        TestStream stream(factory, inPlace ? &devices : nullptr, nullptr, inPlace ? nullptr : &marker,
                          channels, inPlace);
        Check(stream.Ready(), "Mic: LockForProcess");
        if (!stream.Ready()) continue;
        std::vector<float> input(kFrames * channels), output;
        // Bypass must not even canonicalize -0, a denormal or a NaN payload.
        input[0] = -0.0f;
        input[1] = std::bit_cast<float>(uint32_t{1});
        input[2] = std::bit_cast<float>(0x7fc00abcu);
        Check(stream.Run(input, output) == BUFFER_VALID &&
              !std::memcmp(input.data(), output.data(), input.size() * sizeof(float)), "Bit-exact bypass");
        Check(stream.Run(input, output, true) == BUFFER_SILENT, "Silent capture reported");

        sound.eq.enabled = 1;
        sound.eq.bands = 16;
        sound.eq.gain_tenths[10] = 120;
        Check(WriteSound(settings, sound) && stream.WaitFor(0), "16-band EQ enabled on the fly");
        for (UINT32 i = 0; i < kFrames; ++i) {
            input[channels * i] = 0.1f * std::sin(i * (6.28318530718f / 24.0f));
            if (channels == 2) input[2 * i + 1] = 0.0f;
        }
        bool valid = true, isolated = true;
        for (int b = 0; b < 10; ++b) valid = valid && stream.Run(input, output) == BUFFER_VALID;
        double energy = 0.0;
        for (UINT32 i = 0; valid && i < kFrames; ++i) {
            energy += static_cast<double>(output[channels * i]) * output[channels * i];
            if (channels == 2 && std::abs(output[2 * i + 1]) > 1e-8f) isolated = false;
        }
        const double gain = std::sqrt(energy / (kFrames * 0.005));
        Check(valid && gain > 3.9 && gain < 4.1 && isolated, "+12 dB at 2 kHz, no crosstalk or AGC");
        for (UINT32 i = 0; i < kFrames; ++i) {
            input[channels * i] = 0.1f * std::sin(i * (6.28318530718f / 6.0f));
            if (channels == 2) input[2 * i + 1] = 0.1f * std::sin(i * (6.28318530718f / 24.0f));
        }
        for (int b = 0; b < 10; ++b) valid = valid && stream.Run(input, output) == BUFFER_VALID;
        energy = 0.0;
        for (UINT32 i = 0; valid && i < kFrames; ++i)
            energy += static_cast<double>(output[channels * i]) * output[channels * i];
        Check(valid && std::abs(std::sqrt(energy / (kFrames * 0.005)) - 1.0) < 0.03, "Unity gain out of band");
        if (channels == 2) {
            double rightEnergy = 0.0;
            for (UINT32 i = 0; valid && i < kFrames; ++i)
                rightEnergy += static_cast<double>(output[2 * i + 1]) * output[2 * i + 1];
            Check(valid && std::abs(std::sqrt(rightEnergy / (kFrames * 0.005)) - 3.981) < 0.03,
                  "Right channel also processed: +12 dB at 2 kHz");
        }
        sound.eq.enabled = 0;
        Check(WriteSound(settings, sound) && stream.WaitFor(1) && stream.Stays(1), "Exact bypass restored on the fly");
        sound.input_gain_db = -6;
        Check(WriteSound(settings, sound) && stream.WaitFor(0), "Preamp only: EQ still disabled");
        valid = stream.Run(input, output) == BUFFER_VALID;
        for (size_t i = 0; valid && i < input.size(); ++i)
            valid = std::abs(output[i] - input[i] * 0.5011872f) < 1e-6f;
        Check(valid, "Capture gain -6 dB independent of the EQ and the output gain");
        auto neutral = sound;
        neutral.input_gain_db = 0;
        Check(WriteSound(settings, neutral) && stream.WaitFor(1), "Preamp only back to bypass");
        Check(WritePreamps(settings, MAXIMUS_PREAMP_CLEAN, MAXIMUS_PREAMP_12AX7) && stream.WaitFor(0),
              "Mic tube enabled without changing the output scene");
        for (UINT32 i = 0; i < kFrames; ++i) {
            input[channels*i] = static_cast<float>(.45 * std::sin(i * (6.28318530718 / 48.0)));
            if (channels == 2) input[2*i+1] = 0;
        }
        bool independent = true;
        for (int b = 0; b < 25; ++b) independent = independent && stream.Run(input, output) == BUFFER_VALID;
        if (channels == 2) for (UINT32 i = 0; independent && i < kFrames; ++i)
            independent = std::abs(output[2*i+1]) < 1e-6;
        Check(independent && ThirdHarmonic(output, channels) > .012,
              "Mic 12AX7: third harmonic measured, no routing of the 3D scene to the other channel");
        // BUFFER_SILENT on a non-zero buffer: the tube must not sustain noise or an offset.
        bool quiet = false;
        for (int b = 0; b < 240 && !quiet; ++b) {
            const auto flag = stream.Run(input, output, true);
            if (flag == BUFFER_INVALID) break;
            quiet = flag == BUFFER_SILENT && std::all_of(output.begin(), output.end(), [](float v) { return v == 0; });
        }
        Check(quiet, "Mic tube: back to digital silence after the DC filter tail");
        Check(WritePreamps(settings, MAXIMUS_PREAMP_12AX7, MAXIMUS_PREAMP_CLEAN) && stream.WaitFor(1),
              "Output tube only: mic back to bit-exact bypass");
        // Mic latency of 10 ms = one block: each block comes out in the next block, intact.
        neutral.fx.input_preamp.delay_ms = 10;
        Check(WriteSound(settings, neutral) && stream.WaitFor(0), "Mic latency enabled on the fly");
        std::vector<float> previous(input.size());
        uint32_t seed = 12345;
        bool delayed = true;
        for (int b = 0; b < 6 && delayed; ++b) {
            for (float& v : input) v = static_cast<float>(((seed = seed * 1664525u + 1013904223u) >> 8) / 16777216.0 - .5) * .5f;
            delayed = stream.Run(input, output) == BUFFER_VALID;
            for (size_t i = 0; delayed && b >= 2 && i < input.size(); ++i) delayed = std::abs(output[i] - previous[i]) < 1e-6f;
            previous = input;
        }
        Check(delayed, "Mic latency: output identical to the previous block");
        neutral.fx.input_preamp.delay_ms = 0;
        Check(WriteSound(settings, neutral) && stream.WaitFor(1) && stream.Stays(1), "Mic latency removed: bit-exact bypass");
        sound.input_pitch = 12;
        sound.eq.enabled = 1;
        Check(WriteSound(settings, sound) && stream.WaitFor(0), "Capture preamp and pitch shift active");
        for (UINT32 i = 0; i < kFrames; ++i)
            input[channels * i] = 0.1f * std::sin(i * (6.28318530718f / 48.0f));
        valid = true;
        for (int b = 0; b < 30; ++b) valid = valid && stream.Run(input, output) == BUFFER_VALID;
        double re = 0.0, im = 0.0;
        for (UINT32 i = 0; valid && i < kFrames; ++i) {
            re += output[channels * i] * std::cos(i * (6.28318530718 / 24.0));
            im += output[channels * i] * std::sin(i * (6.28318530718 / 24.0));
        }
        const double amplitude = 2.0 * std::hypot(re, im) / kFrames;
        Check(valid && amplitude > 0.19 && amplitude < 0.21, "1 kHz -> 2 kHz, -6 dB then EQ +12 dB");
        Check(stream.Run(input, output, true) == BUFFER_VALID, "Pitch tail delivered even on silent input");
        sound.eq.enabled = sound.input_gain_db = sound.input_pitch = 0;
        Check(WriteSound(settings, sound) && stream.WaitFor(1) && stream.Stays(1), "Back to neutral after the pitch fade");
    }
    Check(WritePreamps(settings, MAXIMUS_PREAMP_CLEAN, MAXIMUS_PREAMP_12AX7), "Mic array: tube requested");
    // Without a declared geometry, pairs (0,1) and (2,3) are treated as two stereo mics: no placement is invented.
    std::vector<float> input(kFrames * 4), output;
    for (unsigned c = 0; c < 4; ++c) input[4 * (10 + 3*c) + c] = float(c+1) * .1f;
    bool ready = false, placed = false, treated = false;
    for (int attempt = 0; attempt < 100 && !treated; ++attempt) {
        if (attempt) Sleep(30);
        TestStream array(factory, &devices, nullptr, nullptr, 4, false);
        ready = array.Ready() && array.Run(input, output) == BUFFER_VALID && array.Latency() == 0;
        if (!ready) break;
        treated = output != input;
        placed = true;
        for (unsigned c = 0; c < 4; ++c) {
            const UINT32 at = 10 + 3*c;
            for (UINT32 i = 0; i < at; ++i) placed = placed && output[4*i + c] == 0.0f;
            placed = placed && std::abs(output[4*at + c] - input[4*at + c]) < .01f * input[4*at + c];
        }
    }
    Check(ready && placed && treated,
          "Four-mic array: each channel processed by the tube, without latency or crosstalk");
}

// True when the effect id is in the list reported by the APO.
bool Has(const std::vector<GUID>& list, const GUID& id) {
    return std::find(list.begin(), list.end(), id) != list.end();
}

// The list of effects that the APO reports to Windows (IAudioSystemEffects2) must follow the real settings: headphones
// or speakers mode, equalizer, ambience and Night profile, a disabled output (empty list), the mic (equalizer only,
// no latency) and 5.1 (no spatial sound). The change event handed by Windows must be signaled on each change, and the
// voice effects (echo cancellation, noise suppression, automatic gain) must never be claimed, as they are not done.
void TestEffectsList(IClassFactory* factory, HKEY settings) {
    Device deviceA(L"{0.0.0.00000000}.{AAAAAAAA-0000-4000-8000-00000000000A}");
    Devices devicesA(&deviceA);
    auto sound = maximus_eq::defaults;
    sound.ambience_percent = 0;
    RegDeleteValueW(settings, maximus_settings::kDisabledEndpointsValue);
    Check(WriteSound(settings, sound) && WriteSetting(settings, maximus_settings::kOutputModeValue, MAXIMUS_OUTPUT_BINAURAL) &&
          WriteSetting(settings, maximus_settings::kProfileValue, MAXIMUS_PROFILE_GOD), "Reported effects: flat EQ, no ambience, headphones");
    TestStream stereo(factory, &devicesA, nullptr, nullptr);
    std::vector<GUID> list;
    bool voice = false;
    // only: the list must contain exactly these effects. waitList: polls the list for up to 3 s, because the watcher
    // thread publishes a registry change with a short delay, and remembers if a voice effect ever showed up.
    const auto only = [&](std::initializer_list<GUID> ids) {
        if (list.size() != ids.size()) return false;
        for (const GUID& id : ids) if (!Has(list, id)) return false;
        return true;
    };
    const auto waitList = [&](TestStream& stream, std::initializer_list<GUID> ids, HANDLE changed = nullptr) {
        const ULONGLONG deadline = GetTickCount64() + 3000;
        while (stream.Effects(list, changed)) {
            voice = voice || Has(list, AUDIO_EFFECT_TYPE_ACOUSTIC_ECHO_CANCELLATION) ||
                    Has(list, AUDIO_EFFECT_TYPE_NOISE_SUPPRESSION) || Has(list, AUDIO_EFFECT_TYPE_AUTOMATIC_GAIN_CONTROL);
            if (only(ids)) return true;
            if (GetTickCount64() > deadline) return false;
            Sleep(10);
        }
        return false;
    };
    Check(stereo.Ready() && waitList(stereo, {AUDIO_EFFECT_TYPE_VIRTUAL_HEADPHONES}),
          "Stereo in headphone mode: only virtual headphones reported");
    Check(stereo.Latency() == 13541, "Stereo GetLatency: 65 limiter frames at 48 kHz (13541 x 100 ns)");

    HANDLE changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const auto signaled = [&] { return WaitForSingleObject(changed, 3000) == WAIT_OBJECT_0; };
    Check(changed && stereo.Effects(list, changed), "Change event handed to the APO");
    sound.eq.enabled = 1;
    sound.eq.bands = 32;
    sound.eq.gain_tenths[31] = 60;
    Check(WriteSound(settings, sound) && signaled() &&
          waitList(stereo, {AUDIO_EFFECT_TYPE_EQUALIZER, AUDIO_EFFECT_TYPE_VIRTUAL_HEADPHONES}, changed),
          "EQ enabled: event signaled, equalizer added to the list");
    Check(WriteSetting(settings, maximus_settings::kOutputModeValue, MAXIMUS_OUTPUT_SPEAKERS) && signaled() &&
          waitList(stereo, {AUDIO_EFFECT_TYPE_EQUALIZER, AUDIO_EFFECT_TYPE_VIRTUAL_SURROUND}, changed),
          "Speaker mode: event signaled, virtual surround instead of headphones");
    sound.ambience_percent = 100;
    Check(WriteSound(settings, sound) && WriteSetting(settings, maximus_settings::kProfileValue, MAXIMUS_PROFILE_NIGHT) &&
          waitList(stereo, {AUDIO_EFFECT_TYPE_EQUALIZER, AUDIO_EFFECT_TYPE_VIRTUAL_SURROUND,
                            AUDIO_EFFECT_TYPE_ENVIRONMENTAL_EFFECTS, AUDIO_EFFECT_TYPE_DYNAMIC_RANGE_COMPRESSION}, changed),
          "Ambience and Night profile: environment and compression reported");
    ResetEvent(changed);
    Check(WriteDisabled(settings, {L"{aaaaaaaa-0000-4000-8000-00000000000a}"}) && signaled() && waitList(stereo, {}, changed),
          "Output disabled: event signaled, empty list");
    RegDeleteValueW(settings, maximus_settings::kDisabledEndpointsValue);

    Device mic(L"{0.0.1.00000000}.{eeeeeeee-0000-4000-8000-00000000000e}", eCapture);
    Devices micDevices(&mic);
    TestStream capture(factory, &micDevices, nullptr, nullptr);
    Check(capture.Ready() && waitList(capture, {AUDIO_EFFECT_TYPE_EQUALIZER}) && capture.Latency() == 0,
          "Mic: only the equalizer reported, no latency");
    TestStream surround(factory, nullptr, nullptr, nullptr, 6, false, kClsid, KSAUDIO_SPEAKER_5POINT1_SURROUND);
    Check(surround.Ready() && waitList(surround, {AUDIO_EFFECT_TYPE_EQUALIZER}),
          "5.1: equalizer only, no spatial sound reported");
    Check(!voice, "AEC, noise suppression and AGC are never reported");
    if (changed) CloseHandle(changed);
    WriteSetting(settings, maximus_settings::kOutputModeValue, MAXIMUS_OUTPUT_BINAURAL);
    WriteSetting(settings, maximus_settings::kProfileValue, MAXIMUS_PROFILE_GOD);
}

// Highest absolute sample of a block.
float Peak(const std::vector<float>& samples) {
    float peak = 0.0f;
    for (float x : samples) peak = std::max(peak, std::abs(x));
    return peak;
}

// Tail of an effect on silent input: after a tone, the echo repeat (about 268 ms later) must still be delivered as a
// valid buffer even though the engine flags the input as silent; once the tail has been inaudible for 1.5 s the APO
// goes to sleep (BUFFER_SILENT, zeros, no processing) and wakes immediately on a signal. A disabled output must pass
// silence through at once. Without this the echo would be cut or the CPU kept busy on idle streams.
void TestRenderTail(IClassFactory* factory, HKEY settings) {
    // Echo at 268 ms (color 50%); the non-flat EQ makes the registry publication observable through the effects list.
    auto sound = maximus_eq::defaults;
    sound.ambience_percent = 0;
    sound.eq.enabled = 1;
    sound.eq.bands = 16;
    sound.eq.gain_tenths[4] = 30;
    sound.fx.output_mask = 1u << MAXIMUS_FX_ECHO;
    sound.fx.amount[MAXIMUS_FX_ECHO] = 60;
    sound.fx.color[MAXIMUS_FX_ECHO] = 50;
    Check(WriteSound(settings, sound), "Output echo requested");
    TestStream stream(factory, nullptr, nullptr, nullptr);
    std::vector<GUID> list;
    bool published = false;
    for (const ULONGLONG deadline = GetTickCount64() + 3000; !published && GetTickCount64() < deadline;) {
        published = stream.Effects(list) && Has(list, AUDIO_EFFECT_TYPE_EQUALIZER);
        if (!published) Sleep(10);
    }
    std::vector<float> tone(2 * kFrames), silence(2 * kFrames), output;
    for (UINT32 i = 0; i < kFrames; ++i) tone[2*i] = tone[2*i+1] = .2f * std::sin(i * (6.28318530718f / 48.0f));
    bool valid = stream.Ready() && published;
    for (int b = 0; valid && b < 3; ++b) valid = stream.Run(tone, output) == BUFFER_VALID;
    std::vector<float> peaks;
    int sleeping = -1;
    for (int b = 0; valid && b < 3000 && sleeping < 0; ++b) {
        const APO_BUFFER_FLAGS flag = stream.Run(silence, output, true);
        peaks.push_back(Peak(output));
        if (flag == BUFFER_SILENT) {
            sleeping = b;
            valid = peaks.back() == 0.0f;
        } else {
            valid = flag == BUFFER_VALID;
        }
    }
    // Silent blocks are fed one by one: blocks 12 to 19 are quiet (before the repeat), blocks 22 to 29 contain the echo;
    // the repeat must be above 0.01 and at least 4 times louder than the quiet part, and the sleep must start only after
    // the tail (more than 170 blocks = 1.7 s).
    const float before = peaks.size() > 30 ? *std::max_element(peaks.begin() + 12, peaks.begin() + 20) : 0.0f;
    const float echo = peaks.size() > 30 ? *std::max_element(peaks.begin() + 22, peaks.begin() + 30) : 0.0f;
    std::printf("Tail: before the echo %.6f, repeat %.4f, sleep at block %d\n", before, echo, sleeping);
    Check(valid && echo > .01f && echo > 4 * before, "Silent input: echo repeat delivered (BUFFER_VALID)");
    Check(valid && sleeping > 170, "Sleep after 1.5 s of inaudible tail: BUFFER_SILENT and zeros");
    Check(stream.Run(silence, output, true) == BUFFER_SILENT && Peak(output) == 0.0f, "Asleep: silence reported without processing");
    Check(stream.Run(tone, output) == BUFFER_VALID && Peak(output) > .05f && output != tone, "Immediate wake-up on a signal");

    Device deviceA(L"{0.0.0.00000000}.{AAAAAAAA-0000-4000-8000-00000000000A}");
    Devices devicesA(&deviceA);
    Check(WriteDisabled(settings, {L"{aaaaaaaa-0000-4000-8000-00000000000a}"}), "Registry: output A disabled");
    TestStream disabled(factory, &devicesA, nullptr, nullptr);
    Check(disabled.Ready() && disabled.WaitFor(1) && disabled.Run(silence, output, true) == BUFFER_SILENT &&
          Peak(output) == 0.0f, "Output disabled: silent input comes out silent immediately");
    RegDeleteValueW(settings, maximus_settings::kDisabledEndpointsValue);
}

// Writes the output options record (balance, true peak ceiling) read by the DLL.
bool WriteOutputOptions(HKEY settings, const MaximusOutputOptions& options) {
    return RegSetValueExW(settings, maximus_settings::kOutputOptionsValue, 0, REG_BINARY,
                          reinterpret_cast<const BYTE*>(&options), sizeof(options)) == ERROR_SUCCESS;
}

// The output options travel through the registry, the watcher thread, the published settings and the engine.
void TestOutputOptions(IClassFactory* factory, HKEY settings) {
    auto dry = maximus_eq::defaults;
    dry.ambience_percent = 0;
    Check(WriteSound(settings, dry), "Output options: plain sound settings");
    TestStream stream(factory, nullptr, nullptr, nullptr);
    std::vector<float> signal(2 * kFrames), output;
    const auto play = [&](float amplitude) {
        for (UINT32 i = 0; i < kFrames; ++i)
            signal[2*i] = signal[2*i+1] = amplitude * std::sin(i * (6.28318530718f / 48.0f));
    };
    // Peaks of the left and right channels over the second half of a block.
    const auto peaks = [&](double& left, double& right) {
        if (!stream.Ready() || stream.Run(signal, output) != BUFFER_VALID) return false;
        left = right = 0.0;
        for (UINT32 i = kFrames / 2; i < kFrames; ++i) {
            left = std::max(left, static_cast<double>(std::abs(output[2*i])));
            right = std::max(right, static_cast<double>(std::abs(output[2*i+1])));
        }
        return true;
    };
    const auto wait = [&](const auto& reached) {
        for (int block = 0; block < 400; ++block) {
            double left = 0.0, right = 0.0;
            if (!peaks(left, right)) return false;
            if (reached(left, right)) return true;
            Sleep(10);
        }
        return false;
    };

    play(0.25f);
    Check(wait([](double l, double r) { return l > 0.05 && r > 0.05; }), "Output options: both channels play when nothing is set");
    MaximusOutputOptions options = maximus_output::defaults;
    options.balance = 100;
    Check(WriteOutputOptions(settings, options) && wait([](double l, double r) { return l == 0.0 && r > 0.05; }),
          "Output options: balance +100 silences the left channel only");
    options.balance = -100;
    Check(WriteOutputOptions(settings, options) && wait([](double l, double r) { return l > 0.05 && r == 0.0; }),
          "Output options: balance -100 silences the right channel only");
    options = maximus_output::defaults;
    Check(WriteOutputOptions(settings, options) && wait([](double l, double r) { return l > 0.05 && r > 0.05; }),
          "Output options: the neutral options bring both channels back");

    play(0.99f);
    options.ceiling_tenths = -120;
    constexpr double ceiling = 0.25118864;
    Check(WriteOutputOptions(settings, options) &&
              wait([&](double l, double r) { return std::max(l, r) <= ceiling + 1e-6 && std::min(l, r) > 0.2; }),
          "Output options: a -12 dBTP ceiling limits the output without silencing it");
    options.ceiling_tenths = 0; // invalid: the effect refuses the record and keeps the neutral options
    Check(WriteOutputOptions(settings, options) && wait([&](double l, double r) { return std::min(l, r) > ceiling + 0.01; }),
          "Output options: an invalid record is refused, the default ceiling is back");
    RegDeleteValueW(settings, maximus_settings::kOutputOptionsValue);
}

// Fake outer object for COM aggregation: the APO must delegate AddRef, Release and QueryInterface of its interfaces to
// it, so the test counts the references taken on this object.
class Outer final : public IUnknown {
public:
    std::atomic<ULONG> refs{1};
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = (riid == __uuidof(IUnknown)) ? static_cast<IUnknown*>(this) : nullptr;
        if (!*ppv) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs; }
    STDMETHODIMP_(ULONG) Release() override { return --refs; }
};
}

// Looks in the INF (RenderPack or CapturePack section) for the APO class that the INF registers as the MFX effect of
// the effect pack queried by the studio, so the test follows what is really installed. ERROR_NOT_FOUND when missing.
static HRESULT PackClassFromInf(HINF inf, bool capture, CLSID& clsid) {
    INFCONTEXT line{};
    const auto path = std::wstring(L"EffectPackRegistration\\") +
        (capture ? maximus_pack::captureId : maximus_pack::renderId) + L"\\FxProperties";
    // Like the Microsoft packs, render and capture declare their APO as MFX (PKEY_FX_ModeEffectClsid).
    const auto slot = L"{D04E05A6-594B-4FB6-A80D-01AF5EED7D1D},6";
    if (inf != INVALID_HANDLE_VALUE && SetupFindFirstLineW(inf, capture ? L"CapturePack" : L"RenderPack", nullptr, &line)) {
        do {
            wchar_t key[256], name[80], value[80];
            if (SetupGetStringFieldW(&line, 2, key, ARRAYSIZE(key), nullptr) && !_wcsicmp(key, path.c_str()) &&
                SetupGetStringFieldW(&line, 3, name, ARRAYSIZE(name), nullptr) && !_wcsicmp(name, slot) &&
                SetupGetStringFieldW(&line, 5, value, ARRAYSIZE(value), nullptr)) return IIDFromString(value, &clsid);
        } while (SetupFindNextLine(&line, &line));
    }
    return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

// Order of the run: private registry, load the DLL, class factory, COM aggregation, the audio test groups, then the
// effect pack classes of the INF and finally the unload check and cleanup.
int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::printf("Usage: maximus_apo_com_test <MaximusAPO.dll> <MaximusAudioEffects.inf>\n");
        return 2;
    }
    // HKLM\SOFTWARE\MaximusAudio is read by the DLL: HKLM is redirected for the whole process to
    // HKCU\Software\MaximusAudioTest\HKLM before it is loaded.
    const std::wstring testRoot = std::wstring(kTestRoot) + L"-" + std::to_wstring(GetCurrentProcessId());
    RegDeleteTreeW(HKEY_CURRENT_USER, testRoot.c_str());
    HKEY fakeMachine = nullptr;
    HKEY settings = nullptr;
    const std::wstring fakeMachinePath = testRoot + L"\\HKLM";
    if (RegCreateKeyExW(HKEY_CURRENT_USER, fakeMachinePath.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr,
                        &fakeMachine, nullptr) != ERROR_SUCCESS ||
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, fakeMachine) != ERROR_SUCCESS ||
        RegCreateKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0, nullptr, 0, KEY_SET_VALUE | KEY_QUERY_VALUE,
                        nullptr, &settings, nullptr) != ERROR_SUCCESS) {
        std::printf("Cannot redirect the test registry\n");
        return 2;
    }
    RegCloseKey(fakeMachine);

    HMODULE dll = LoadLibraryW(argv[1]);
    if (!dll) {
        std::printf("LoadLibrary failed: %lu\n", GetLastError());
        return 2;
    }
    using GetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
    using CanUnloadFn = HRESULT(STDAPICALLTYPE*)();
    auto getClassObject = reinterpret_cast<GetClassObjectFn>(GetProcAddress(dll, "DllGetClassObject"));
    auto canUnload = reinterpret_cast<CanUnloadFn>(GetProcAddress(dll, "DllCanUnloadNow"));
    if (!getClassObject || !canUnload) {
        std::printf("COM exports missing\n");
        return 2;
    }

    IClassFactory* factory = nullptr;
    Check(SUCCEEDED(getClassObject(kClsid, __uuidof(IClassFactory), reinterpret_cast<void**>(&factory))) && factory,
          "DllGetClassObject");
    if (!factory) return 1;

    // Rules of COM aggregation checked below: the inner IUnknown is distinct from the outer one, interfaces count
    // their references on the outer object, and DllCanUnloadNow refuses while an object lives.
    {
        Outer outer;
        IUnknown* inner = nullptr;
        HRESULT hr = factory->CreateInstance(&outer, __uuidof(IUnknown), reinterpret_cast<void**>(&inner));
        Check(SUCCEEDED(hr) && inner && inner != &outer, "Aggregated creation (inner IUnknown)");
        if (inner) {
            const ULONG before = outer.refs.load();
            IAudioProcessingObject* apo = nullptr;
            hr = inner->QueryInterface(__uuidof(IAudioProcessingObject), reinterpret_cast<void**>(&apo));
            Check(SUCCEEDED(hr) && apo && outer.refs.load() == before + 1,
                  "Aggregated interface: reference counted by the outer object");
            if (apo) {
                IUnknown* identity = nullptr;
                apo->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&identity));
                Check(identity == &outer, "Aggregated interface: QueryInterface delegated to the outer object");
                if (identity) identity->Release();
                APOInitBaseStruct init{sizeof(init), kClsid};
                Check(SUCCEEDED(apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init))),
                      "Initialize through the aggregated object");
                apo->Release();
            }
            Check(outer.refs.load() == before, "Outer object: references released");
            Check(canUnload() == S_FALSE, "DllCanUnloadNow refuses while the aggregated object is alive");
            Check(inner->Release() == 0, "Release of the inner IUnknown");
        }

        IUnknown* rejected = reinterpret_cast<IUnknown*>(1);
        hr = factory->CreateInstance(&outer, __uuidof(IAudioProcessingObject), reinterpret_cast<void**>(&rejected));
        Check(hr == CLASS_E_NOAGGREGATION && rejected == nullptr, "Aggregation without IUnknown rejected");
    }

    {
        IAudioProcessingObject* apo = nullptr;
        HRESULT hr = factory->CreateInstance(nullptr, __uuidof(IAudioProcessingObject), reinterpret_cast<void**>(&apo));
        Check(SUCCEEDED(hr) && apo, "Non-aggregated creation");
        if (apo) {
            IUnknown* first = nullptr;
            IUnknown* second = nullptr;
            IAudioSystemEffects2* effects = nullptr;
            apo->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&first));
            Check(SUCCEEDED(apo->QueryInterface(__uuidof(IAudioSystemEffects2), reinterpret_cast<void**>(&effects))) &&
                      effects && SUCCEEDED(effects->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&second))) &&
                      first && first == second,
                  "Non-aggregated: stable IUnknown identity");
            if (second) second->Release();
            if (effects) effects->Release();
            if (first) first->Release();
            Check(apo->Release() == 0, "Non-aggregated: release");
        }
    }

    TestSettingsChannel(factory, settings);
    TestSpeakerLayouts(factory, settings);
    TestCapture(factory, settings);
    // Scene and preamp values written by the previous groups are cleared so the next groups start from the defaults.
    RegDeleteValueW(settings, maximus_settings::kSceneValue);
    RegDeleteValueW(settings, maximus_settings::kPreampValue);
    TestEffectsList(factory, settings);
    TestRenderTail(factory, settings);
    TestOutputOptions(factory, settings);

    // Effect packs: the CLSID alone (no FxProperties marker) must select the DSP. The render pack must process the
    // signal, the capture pack must apply exactly the -6 dB mic gain (0.5011872) and nothing else.
    auto sound = maximus_eq::defaults;
    sound.input_gain_db = -6;
    Check(WriteSound(settings, sound), "Packs: mic preamp only");
    const HINF inf = SetupOpenInfFileW(argv[2], L"AudioProcessingObject", INF_STYLE_WIN4, nullptr);
    for (bool capture : {false, true}) {
        CLSID clsid{};
        Check(SUCCEEDED(PackClassFromInf(inf, capture, clsid)), "The INF maps the pack queried by the studio to an APO");
        IClassFactory* pack = nullptr;
        Check(SUCCEEDED(getClassObject(clsid, IID_IClassFactory, reinterpret_cast<void**>(&pack))) && pack,
              "Pack APO class activatable without global COM");
        if (!pack) continue;
        TestStream stream(pack, nullptr, nullptr, nullptr, 2, false, clsid);
        std::vector<float> input(kFrames * 2, 0.125f), output;
        bool captureGain = false;
        // The mic gain reaches its target within the first 480 frames.
        const bool processed = stream.Ready() && stream.Run(input, output) == BUFFER_VALID &&
                               stream.Run(input, output) == BUFFER_VALID;
        if (processed) {
            captureGain = std::all_of(output.begin(), output.end(), [](float x) {
                return std::abs(x - 0.125f * 0.5011872f) < 1e-6f;
            });
        }
        Check(processed && (capture ? captureGain :
              !captureGain && output != input), "The CLSID routes the signal to the right DSP without an FxProperties marker");
        pack->Release();
    }
    if (inf != INVALID_HANDLE_VALUE) SetupCloseInfFile(inf);
    factory->Release();
    Check(canUnload() == S_OK, "DllCanUnloadNow after release");

    RegCloseKey(settings);
    RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
    RegDeleteTreeW(HKEY_CURRENT_USER, testRoot.c_str());
    std::printf("RESULT: %s (%d failure(s))\n", g_failures == 0 ? "OK" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
