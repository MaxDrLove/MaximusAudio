#pragma once
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <audioenginebaseapo.h>
#include <BaseAudioProcessingObject.h>
#include "MaximusAudio.h"
#include "../engine/UserEqualizer.h"
#include "../engine/ToneStage.h"
#include "../engine/EffectRack.h"
#include <atomic>
#include <vector>

// {7D4A3F21-9B8E-4E2A-B41C-6E9F01A2C301}
DEFINE_GUID(CLSID_MaximusAPO,
    0x7d4a3f21, 0x9b8e, 0x4e2a, 0xb4, 0x1c, 0x6e, 0x9f, 0x01, 0xa2, 0xc3, 0x01);

// Per-instance settings from the tray app, published by the registry watcher thread and read
// lock-free by APOProcess.
struct MaximusApoControl {
    static constexpr uint32_t kProfileMask = 0xFu; // profiles 0..10 on bits 8-11
    static constexpr uint32_t kEnabled = 1u << 16;
    static constexpr uint32_t kValid   = 1u << 24;
    static constexpr unsigned kPreampShift = 25;   // low bits of the tubes (bits 0-3 of PreampModels)
    static constexpr unsigned kPreampHighShift = 12; // high bits (bits 4-7 of PreampModels)
    static constexpr uint32_t kSpatial = 1u << 29;
    // mode | profile << 8 | tubes (high bits) << 12 | kEnabled | scene3d << 17 | kValid | tubes << 25 | kSpatial
    std::atomic<uint32_t> packed{0};
    static constexpr uint32_t PackPreamps(uint32_t pair) noexcept {
        return ((pair & 0xFu) << kPreampShift) | (((pair >> 4) & 0xFu) << kPreampHighShift);
    }
    static constexpr uint32_t Preamps(uint32_t control) noexcept {
        return ((control >> kPreampShift) & 0xFu) | (((control >> kPreampHighShift) & 0xFu) << 4);
    }
    static constexpr uint32_t Profile(uint32_t control) noexcept { return (control >> 8) & kProfileMask; }
    wchar_t endpoint[40]{};          // lowercase "{...}" GUID of the output; empty = unknown
    // Effects list advertised to Windows (IAudioSystemEffects2), guarded by g_settingsLock.
    bool     capture = false;
    bool     stereo = true;
    uint32_t effects = 0;             // last list handed over (kFx* bits)
    HANDLE   effectsChanged = nullptr; // GetEffectsList event (duplicated), signaled when the list changes
};

#pragma AVRT_VTABLES_BEGIN
// COM aggregation: the audio engine (audiodg) creates APOs with an outer IUnknown. The public IUnknown
// then delegates to that outer object, and the inner (non-delegating) IUnknown manages the lifetime.
class CMaximusAPO final
    : public CBaseAudioProcessingObject
    , public IAudioSystemEffects2
{
public:
    CMaximusAPO(IUnknown* outer, const CRegAPOProperties<1>& properties);
    ~CMaximusAPO() override;

    // IUnknown (delegating)
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

    IUnknown* NonDelegatingUnknown() noexcept { return &m_inner; }

    // IAudioProcessingObject
    STDMETHOD(Initialize)(UINT32 cbDataSize, BYTE* pbyData) override;
    STDMETHOD(GetLatency)(HNSTIME* pTime) override; // playback limiter delay; 0 for a microphone
    STDMETHOD(IsInputFormatSupported)(
        IAudioMediaType*  pOutputFormat,
        IAudioMediaType*  pRequestedInputFormat,
        IAudioMediaType** ppSupportedInputFormat) override;
    STDMETHOD(IsOutputFormatSupported)(
        IAudioMediaType*  pInputFormat,
        IAudioMediaType*  pRequestedOutputFormat,
        IAudioMediaType** ppSupportedOutputFormat) override;

    // IAudioProcessingObjectConfiguration
    STDMETHOD(LockForProcess)(
        UINT32                      u32NumInputConnections,
        APO_CONNECTION_DESCRIPTOR** ppInputConnections,
        UINT32                      u32NumOutputConnections,
        APO_CONNECTION_DESCRIPTOR** ppOutputConnections) override;
    STDMETHOD(UnlockForProcess)() override;

    // IAudioProcessingObjectRT (REAL-TIME PATH, NON-PAGEABLE)
    STDMETHOD_(void, APOProcess)(
        UINT32                    u32NumInputConnections,
        APO_CONNECTION_PROPERTY** ppInputConnections,
        UINT32                    u32NumOutputConnections,
        APO_CONNECTION_PROPERTY** ppOutputConnections) override;

    // IAudioSystemEffects2
    STDMETHOD(GetEffectsList)(
        LPGUID* ppEffectsIds,
        UINT*   pcEffects,
        HANDLE  Event) override;

    static const CRegAPOProperties<1> sm_RegProperties;

private:
    class CInnerUnknown final : public IUnknown {
    public:
        explicit CInnerUnknown(CMaximusAPO* owner) noexcept : m_owner(owner) {}
        STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
        STDMETHOD_(ULONG, AddRef)() override;
        STDMETHOD_(ULONG, Release)() override;
    private:
        CMaximusAPO* m_owner;
    };

    HRESULT NonDelegatingQueryInterface(REFIID riid, void** ppv);
    ULONG   NonDelegatingAddRef();
    ULONG   NonDelegatingRelease();

    void IdentifyEndpoint(const APOInitSystemEffects& init);
    void ReleaseProcessingResources() noexcept;
    void ProcessRender(const float* in, float* out, UINT32 frames) noexcept;
    APO_BUFFER_FLAGS ProcessRenderTail(float* out, UINT32 frames) noexcept;
    APO_BUFFER_FLAGS ProcessCapture(const float* in, float* out, UINT32 frames, bool silent) noexcept;

    std::atomic<ULONG> m_refCount{1};
    CInnerUnknown      m_inner{this};
    IUnknown*          m_outer;
    MaximusEngine*     m_engine{nullptr};
    UINT32             m_channels{2};
    UINT32             m_sampleRate{48000};
    bool               m_capture{false};
    bool               m_fixedFlow{false}; // The pack CLSID identifies the direction, even during discovery.
    std::atomic<HNSTIME> m_latency{0};
    // Microphone: one preamp/pitch/effects/EQ strip per channel pair (mono, stereo, microphone array).
    MaximusSoundSettings m_captureSetting{maximus_eq::defaults};
    std::vector<maximus_dsp::ChannelStrip> m_captureStrips;
    maximus_dsp::ChannelPair m_capturePairs[MAXIMUS_MAX_CHANNELS]{};
    UINT32             m_capturePairCount{0};

    MaximusApoControl  m_control;
    bool               m_controlRegistered{false};
    // Real-time path state: the processed output is computed into m_scratch, then crossfaded (about 20 ms)
    // with the original signal when the effect is enabled or disabled for the output.
    uint32_t           m_appliedControl{0};
    uint32_t           m_soundRevision{0};
    uint32_t           m_roomRevision{0};
    uint32_t           m_roomLayoutRevision{0};
    uint32_t           m_peqRevision{0};
    uint32_t           m_outputRevision{0};
    float              m_wetGain{1.0f};
    float              m_wetTarget{1.0f};
    float              m_fadeStep{1.0f / 960.0f};
    float*             m_scratch{nullptr};
    UINT32             m_scratchFrames{0};
    // Silent input: the engine keeps running while its tail (echo, room, pitch) is audible, then goes idle
    // after m_tailFrames frames below -120 dBFS.
    bool               m_idle{false};
    UINT32             m_silentFrames{0};
    UINT32             m_tailFrames{72000};
};
#pragma AVRT_VTABLES_END