#pragma once
// Public C interface of the Maximus audio engine, the one header an application or the sAPO effect needs.
// The engine is an opaque handle: create it once (this allocates), feed it interleaved float blocks from the audio
// callback (which must not allocate or block) and change its settings between blocks. Plain C types and fixed-size
// structs keep the layout stable across compilers. Structs marked as persisted are stored by the studio and read
// by the effect, so their size and field layout must not change; persisted enumerations only grow at the end.
#include <stdint.h>

// Symbol visibility: static build, DLL export when building the engine, DLL import for its users.
#if defined(MAXIMUS_STATIC)
  #define MAXIMUS_API
#elif defined(_WIN32)
  #if defined(MAXIMUS_BUILDING_DLL)
    #define MAXIMUS_API __declspec(dllexport)
  #else
    #define MAXIMUS_API __declspec(dllimport)
  #endif
#else
  #define MAXIMUS_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Opaque engine handle: created by maximus_create, released by maximus_destroy.
typedef struct MaximusEngine MaximusEngine;

// ---- Output modes and rooms --------------------------------------------------------------------------------------

// How the sound is rendered for the playback device in front of the listener.
typedef enum MaximusOutputMode {
    MAXIMUS_OUTPUT_BINAURAL   = 0,  // Headphones (HRTF + real room congruence)
    MAXIMUS_OUTPUT_SPEAKERS   = 1,  // Speakers (stereo; multichannel: each channel is processed without spatialization)
    MAXIMUS_OUTPUT_TRANSAURAL = 2,  // Near speakers + regularized XTC
    MAXIMUS_OUTPUT_CROSSFEED  = 3,  // Headphones, natural crossfeed without HRTF (music, long listening)
    MAXIMUS_OUTPUT_SOUNDBAR   = 4,  // TV or soundbar: wide virtual stage, dialogue anchored in the center
    MAXIMUS_OUTPUT_LAPTOP     = 5,  // Small speakers: virtual bass, loudness compensation, widening
    MAXIMUS_OUTPUT_CAR        = 6,  // Car cabin: image centered on the driver (time alignment of the sides)
    MAXIMUS_OUTPUT_MONO       = 7,  // One speaker or accessibility: mono mix, clarity
    MAXIMUS_OUTPUT_COUNT      = 8   // The identifiers are persisted: append only
} MaximusOutputMode;

// Room ambience of MaximusSoundSettings.ambience; the identifiers are persisted: append only.
typedef enum MaximusAmbience {
    MAXIMUS_AMBIENCE_PROFILE      = 0,  // follows the content profile
    MAXIMUS_AMBIENCE_STUDIO       = 1,
    MAXIMUS_AMBIENCE_LIVING_ROOM  = 2,
    MAXIMUS_AMBIENCE_CONCERT_HALL = 3,
    MAXIMUS_AMBIENCE_CATHEDRAL    = 4,
    MAXIMUS_AMBIENCE_JAZZ_CLUB    = 5,
    MAXIMUS_AMBIENCE_CINEMA       = 6,
    MAXIMUS_AMBIENCE_OPEN_AIR     = 7,
    MAXIMUS_AMBIENCE_BATHROOM     = 8,
    MAXIMUS_AMBIENCE_CAR          = 9,
    MAXIMUS_AMBIENCE_STADIUM      = 10,
    MAXIMUS_AMBIENCE_MY_ROOM      = 11, // reverberation and speaker geometry of the MaximusRoom set by the user
    MAXIMUS_AMBIENCE_COUNT        = 12
} MaximusAmbience;

// The room of the user (stereo pair of speakers and one listener), in meters. Plan view: x runs from the left wall to
// the right wall, y from the front wall (the one the speakers usually face) to the back wall, z from the floor up. A
// listener with yaw 0 looks at the front wall; a positive yaw turns to the right.
enum { MAXIMUS_ROOM_VERSION = 1, MAXIMUS_ROOM_SURFACES = 6 };
typedef struct MaximusRoom {
    uint32_t version;                         // MAXIMUS_ROOM_VERSION
    float    width_m, depth_m, height_m;      // interior size: 1.5..30, 1.5..30, 1.8..12
    float    absorption[MAXIMUS_ROOM_SURFACES]; // average absorption 0.02..0.99: left, right, front, back, floor, ceiling
    float    listener_m[3];                   // ears: x, y, z inside the room
    float    listener_yaw_deg;                // -180..180
    float    speaker_m[2][3];                 // left, right acoustic centers inside the room
    uint32_t reserved[8];                     // zero
} MaximusRoom;

// Speaker layout of a multichannel room. The numbers read main speakers, subwoofers, then height speakers.
enum { MAXIMUS_ROOM_LAYOUT_VERSION = 1, MAXIMUS_ROOM_MAX_SPEAKERS = 16, MAXIMUS_ROOM_LAYOUT_COUNT = 11 };
typedef enum MaximusRoomLayoutId {
    MAXIMUS_ROOM_LAYOUT_2_0 = 0,
    MAXIMUS_ROOM_LAYOUT_2_1 = 1,
    MAXIMUS_ROOM_LAYOUT_3_1 = 2,
    MAXIMUS_ROOM_LAYOUT_4_0 = 3,
    MAXIMUS_ROOM_LAYOUT_5_1 = 4,
    MAXIMUS_ROOM_LAYOUT_6_1 = 5,
    MAXIMUS_ROOM_LAYOUT_7_1 = 6,
    MAXIMUS_ROOM_LAYOUT_5_1_2 = 7,
    MAXIMUS_ROOM_LAYOUT_7_1_2 = 8,
    MAXIMUS_ROOM_LAYOUT_7_1_4 = 9,
    MAXIMUS_ROOM_LAYOUT_9_1_6 = 10
} MaximusRoomLayoutId;
typedef struct MaximusRoomLayout {
    uint32_t version;
    uint32_t layout;
    uint32_t channel_mask;
    uint32_t speaker_count;
    float speaker_m[MAXIMUS_ROOM_MAX_SPEAKERS][3]; // channel-mask order, x/y/z in room meters
    uint32_t reserved[4];
} MaximusRoomLayout;

// ---- Content profile and engine configuration ---------------------------------------------------------------------

// What the user is listening to; the engine tunes its processing for it (see maximus_set_mode).
typedef enum MaximusContentProfile {
    MAXIMUS_PROFILE_FIDELITY    = 0,
    MAXIMUS_PROFILE_IMMERSION   = 1,
    MAXIMUS_PROFILE_COMPETITIVE = 2,
    MAXIMUS_PROFILE_DIALOGUE    = 3,
    MAXIMUS_PROFILE_NIGHT       = 4,
    MAXIMUS_PROFILE_MUSIC       = 5,
    MAXIMUS_PROFILE_CINEMA      = 6,
    MAXIMUS_PROFILE_GAME        = 7,
    MAXIMUS_PROFILE_PODCAST     = 8,
    MAXIMUS_PROFILE_CONCERT     = 9,
    MAXIMUS_PROFILE_GOD         = 10,
    MAXIMUS_PROFILE_COUNT       = 11
} MaximusContentProfile;

// Preamp tubes (12A?7, 5751 and ECC88 triodes, EF86 pentode) and power tubes; the identifiers are persisted.
typedef enum MaximusPreampModel {
    MAXIMUS_PREAMP_CLEAN = 0, MAXIMUS_PREAMP_12AU7 = 1, MAXIMUS_PREAMP_12AT7 = 2, MAXIMUS_PREAMP_12AX7 = 3,
    MAXIMUS_PREAMP_12AY7 = 4, MAXIMUS_PREAMP_5751 = 5, MAXIMUS_PREAMP_ECC88 = 6, MAXIMUS_PREAMP_EF86 = 7,
    MAXIMUS_PREAMP_6V6 = 8, MAXIMUS_PREAMP_6L6GC = 9, MAXIMUS_PREAMP_EL84 = 10, MAXIMUS_PREAMP_EL34 = 11,
    MAXIMUS_PREAMP_KT88 = 12, MAXIMUS_PREAMP_300B = 13,
    MAXIMUS_PREAMP_COUNT = 14
} MaximusPreampModel;

// Creation parameters, read once by maximus_create. The channel count is checked there; the head pose and room
// values are only the initial state of settings that can be changed later with the maximus_set_* functions.
typedef struct MaximusConfig {
    uint32_t              sample_rate;
    uint32_t              max_block_frames;
    MaximusOutputMode     output_mode;
    MaximusContentProfile profile;
    float                 true_peak_limit_db; // output ceiling in dBTP; clamped to -12..-0.1, a non-finite value gives -1
    float                 head_yaw_rad;
    float                 head_pitch_rad;
    float                 real_room_rt60_s;
    float                 sensor_uncertainty; // 0..1
    uint32_t              channels;           // 0 or 2 = stereo; 1..MAXIMUS_MAX_CHANNELS interleaved channels
    uint32_t              channel_mask;       // dwChannelMask (SPEAKER_*); 0 = unknown layout
} MaximusConfig;

// Beyond stereo (FL+FR), the engine processes channels in symmetric pairs (front, rear, side, height), then singly,
// with only preamp, pitch, effects, EQ and the shared limiter: no spatial sound.
enum { MAXIMUS_MAX_CHANNELS = 32 };

// ---- Sound settings: equalizer, effects, gains ----------------------------------------------------------------------

// Graphic equalizer: 8, 16, 24 or 32 bands, logarithmically spaced from 20 Hz to 20 kHz.
enum { MAXIMUS_EQ_MAX_BANDS = 32, MAXIMUS_EQ_MAX_DB = 12 };
typedef struct MaximusEqualizer {
    int32_t enabled;
    int32_t bands;
    int16_t gain_tenths[MAXIMUS_EQ_MAX_BANDS];   // tenths of dB, -120..+120; 0 beyond `bands`
} MaximusEqualizer;

// Creative effects, applied in this order after the preamp and pitch, before the equalizer. Color: distortion tone
// 1.5 to 12 kHz, bitcrush sampling rate 2 to 24 kHz, speed of phaser 0.05 to 5 Hz, flanger 0.05 to 2 Hz, chorus
// 0.1 to 3 Hz and tremolo 1.5 to 12 Hz, echo time 60 to 1200 ms.
typedef enum MaximusEffect {
    MAXIMUS_FX_DISTORTION = 0,
    MAXIMUS_FX_BITCRUSH   = 1,
    MAXIMUS_FX_PHASER     = 2,
    MAXIMUS_FX_FLANGER    = 3,
    MAXIMUS_FX_CHORUS     = 4,
    MAXIMUS_FX_TREMOLO    = 5,
    MAXIMUS_FX_ECHO       = 6,
    MAXIMUS_FX_COUNT      = 7
} MaximusEffect;
enum { MAXIMUS_FX_SLOTS = 8, MAXIMUS_PREAMP_MAX_DELAY_MS = 250 };
// Fine preamp tuning; all zero = original tube, no delay.
typedef struct MaximusPreampTuning {
    int8_t  drive;    // -100..+100: saturation x 4^(drive/100), i.e. x0.25 to x4
    int8_t  bias;     // -100..+100: bias (even harmonics) x (1 + bias/100), i.e. x0 to x2
    uint8_t delay_ms; // 0..MAXIMUS_PREAMP_MAX_DELAY_MS: latency added to realign the sound with the picture
    uint8_t reserved;
} MaximusPreampTuning;
typedef struct MaximusEffectRack {
    uint8_t  output_mask;              // bit i: effect i active on the output (input_mask: on the mic)
    uint8_t  input_mask;
    uint8_t  reserved_mask[2];
    uint8_t  amount[MAXIMUS_FX_SLOTS]; // 0..100 %: intensity (saturation, depth, mix)
    uint8_t  color[MAXIMUS_FX_SLOTS];  // 0..100 %: tone, speed or time depending on the effect
    MaximusPreampTuning output_preamp; // fine tube tuning, saved with the effects (stable format)
    MaximusPreampTuning input_preamp;
    uint32_t reserved;
} MaximusEffectRack;

// One complete user sound setup, validated and applied as a whole (all or nothing). Persisted: the size and field
// offsets are checked by static assertions in EqualizerSettings.h.
typedef struct MaximusSoundSettings {
    MaximusEqualizer eq;
    MaximusEffectRack fx;
    int32_t reserved[2];                   // must be zero
    int32_t output_gain_db, input_gain_db; // independent digital preamps: -18..+12 dB
    int32_t output_pitch, input_pitch;     // semitones: -12..+12; 0 = no transposition
    int32_t ambience;                      // MaximusAmbience
    int32_t ambience_percent, width_percent; // 0..200, 100 = nominal
} MaximusSoundSettings;

// Parametric equalizer (room and speaker correction, the result of the Auto EQ page): up to 16 filters on every
// channel, after the graphic equalizer and before the limiter. Global: it is not part of a profile.
enum { MAXIMUS_PEQ_MAX_FILTERS = 16 };
typedef enum MaximusPeqType {
    MAXIMUS_PEQ_PEAK       = 0,  // bell around hz
    MAXIMUS_PEQ_LOW_SHELF  = 1,  // gain below hz
    MAXIMUS_PEQ_HIGH_SHELF = 2,  // gain above hz
    MAXIMUS_PEQ_HIGH_PASS  = 3,  // no gain
    MAXIMUS_PEQ_LOW_PASS   = 4,  // no gain
    MAXIMUS_PEQ_TYPE_COUNT = 5   // the identifiers are persisted: append only
} MaximusPeqType;
typedef struct MaximusPeqFilter {
    uint16_t type;          // MaximusPeqType
    uint16_t q_hundredths;  // 10..2000: Q 0.10..20.00
    uint32_t hz;            // 20..20000
    int16_t  gain_tenths;   // -240..+120: dB x 10; 0 for the high-pass and the low-pass
    int16_t  reserved;      // zero
} MaximusPeqFilter;
typedef struct MaximusParametricEq {
    int32_t enabled;        // 0 or 1
    int32_t count;          // 0..MAXIMUS_PEQ_MAX_FILTERS; the filters beyond are zero
    int32_t preamp_tenths;  // -240..+120: dB x 10, the headroom the boosts need
    int32_t reserved;       // zero
    MaximusPeqFilter filter[MAXIMUS_PEQ_MAX_FILTERS];
} MaximusParametricEq;

// Output options: channel-level controls applied after the equalizers and before the limiter, on every pair of
// channels (left/right of each pair). Global like the parametric equalizer: they are not part of a profile.
// The neutral setting is balance 0, loudness 0, mono 0, swap 0 and the default ceiling of -1 dBTP.
typedef struct MaximusOutputOptions {
    int32_t balance;         // -100..+100: negative lowers the right channels, positive the left ones
    int32_t loudness;        // 0..100 %: bass and treble lift for quiet listening (up to +6 dB at 110 Hz, +3 dB at 9 kHz)
    int32_t mono;            // 0 or 1: both channels of a pair carry (left + right) / 2
    int32_t swap;            // 0 or 1: left and right exchanged
    int32_t ceiling_tenths;  // -120..-1: output ceiling of the limiter in dBTP x 10
    int32_t reserved[3];     // zero
} MaximusOutputOptions;

// ---- Telemetry and API -----------------------------------------------------------------------------------------------

// Snapshot of the live counters of the engine, for the studio meters and diagnostics.
typedef struct MaximusTelemetry {
    uint64_t processed_blocks;
    float    current_width;
    float    current_externalization;
    float    current_dialogue_gain;
    float    current_f_lock_hz;
    float    safe_fallback_blend; // 0 = nominal, 1 = G_safe active
    float    dose_p0b_ratio;      // normalized cumulative exposure
    float    last_callback_us;
    uint32_t watchdog_triggers;
} MaximusTelemetry;

// Lifecycle: not real-time safe (allocates). maximus_create returns NULL on an invalid configuration or low memory.
MAXIMUS_API MaximusEngine* maximus_create(const MaximusConfig* cfg);
MAXIMUS_API void           maximus_destroy(MaximusEngine* engine);

// Head pose and mode are published as atomics, so they may be called from any thread while audio is running;
// non-finite head angles are replaced by 0.
MAXIMUS_API void maximus_set_head_pose(MaximusEngine* engine, float yaw_rad, float pitch_rad, float pose_uncertainty);
MAXIMUS_API void maximus_set_mode(MaximusEngine* engine, MaximusOutputMode output_mode, MaximusContentProfile profile);
// Call between blocks, on the processing thread. 0 = success, -1 = invalid parameter or non-zero reserved field (unchanged).
MAXIMUS_API int32_t maximus_set_sound_settings(MaximusEngine* engine, const MaximusSoundSettings* sound);
// Same contract: 0 = success, -1 = invalid parameter or a record that is not in canonical form (unchanged). A change
// crossfades over 10 ms; disabled or empty is an exact bypass.
MAXIMUS_API int32_t maximus_set_parametric_eq(MaximusEngine* engine, const MaximusParametricEq* peq);
// Same contract (0 = success, -1 = invalid or non-zero reserved field, unchanged). Changes glide over about 20 ms; the
// neutral options are an exact bypass, except for the ceiling, which always applies once options have been set.
MAXIMUS_API int32_t maximus_set_output_options(MaximusEngine* engine, const MaximusOutputOptions* options);
// Between blocks, output only. Output saturation, bias and latency: MaximusSoundSettings.fx.output_preamp.
MAXIMUS_API int32_t maximus_set_preamp_model(MaximusEngine* engine, MaximusPreampModel model);
// 0 = Maximus spatial sound bypassed (30 ms fade): only preamp, pitch, EQ and limiter stay active. Use when a
// Windows format (Sonic, Dolby, DTS) or no spatial sound is chosen.
MAXIMUS_API void maximus_set_spatial(MaximusEngine* engine, int32_t enabled);
MAXIMUS_API void maximus_set_real_room_rt60(MaximusEngine* engine, float rt60_seconds, float uncertainty);
// Between blocks, on the processing thread. 0 = success, -1 = invalid room (unchanged). Used only while the ambience is
// MAXIMUS_AMBIENCE_MY_ROOM: reflections and reverberation follow the room, and the speaker positions give the virtual
// speaker azimuths (binaural) or the loudspeaker geometry of the crosstalk canceller (transaural).
MAXIMUS_API int32_t maximus_set_room(MaximusEngine* engine, const MaximusRoom* room);
MAXIMUS_API int32_t maximus_set_room_layout(MaximusEngine* engine, const MaximusRoomLayout* layout);

// Processing entry points, called from the audio thread: they never allocate or block.
// Stereo engine only (channels 0 or 2, mask 0 or FL|FR); -1 otherwise.
MAXIMUS_API int32_t maximus_process_stereo_f32(
    MaximusEngine* engine,
    const float*   in_interleaved,
    float*         out_interleaved,
    uint32_t       num_frames
);
// Any format: `channels` samples per frame. In-place processing (in == out) is allowed.
MAXIMUS_API int32_t maximus_process_f32(MaximusEngine* engine, const float* in_interleaved, float* out_interleaved,
                                        uint32_t num_frames);
// Delay introduced by the lookahead limiter (65 frames at 48 kHz).
MAXIMUS_API uint32_t maximus_get_latency_frames(const MaximusEngine* engine);

// Safe from any thread: each field is read from a relaxed atomic, so the values are individually coherent but not
// captured at one single instant.
MAXIMUS_API void maximus_get_telemetry(const MaximusEngine* engine, MaximusTelemetry* out_telemetry);

#ifdef __cplusplus
}
#endif