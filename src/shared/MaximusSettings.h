#pragma once
// Names, encodings and readers of the settings the studio stores in the registry for the effect. The readers do a
// registry read, so they belong to the studio and to the effect watcher thread, never to the audio callback, which
// receives the decoded result instead. A reader never returns a record that failed validation: a missing value gives
// the neutral default, a malformed one gives ERROR_INVALID_DATA, so corrupt data cannot reach the engine.
#include <windows.h>
#include "EqualizerSettings.h"
#include "MaximusRoom.h"
#include "OutputOptionsSettings.h"
#include "ParametricEqSettings.h"
// Shared by the tray app (MaximusAudio.exe, user session) and the sAPO effect (audiodg.exe). The installer creates the
// key and grants users write access; the effect watches it (RegNotifyChangeKeyValue) and applies changes live.
namespace maximus_settings {

// Path under HKEY_LOCAL_MACHINE: one machine-wide location, because the effect runs in another session than the studio.
inline constexpr wchar_t kKeyPath[] = L"SOFTWARE\\MaximusAudio";

// ---- Mode, profile, preamp tubes and 3D scene -------------------------------------------------------------------

// REG_DWORD values: MaximusOutputMode and MaximusContentProfile.
inline constexpr wchar_t kOutputModeValue[] = L"OutputMode";
inline constexpr wchar_t kProfileValue[] = L"Profile";
// REG_BINARY: MaximusSoundSettings. Previous formats are converted only when this value is absent.
inline constexpr wchar_t kSoundValue[] = L"SoundV3";
inline constexpr wchar_t kSoundV2Value[] = L"SoundV2";
inline constexpr wchar_t kLegacySoundValue[] = L"SoundV1";
inline constexpr wchar_t kSceneValue[] = L"Scene3D";
// REG_DWORD: preamp tubes of the output and the mic, 4 bits each. Bits 0-1 / 2-3: low bits of output / mic (format of
// the first four tubes, unchanged); bits 4-5 / 6-7: high bits of output / mic.
inline constexpr wchar_t kPreampValue[] = L"PreampModels";
// One tube index needs 4 bits (14 models). The output and mic pairs are split in two nibbles so that the original
// 2-bit layout stays readable: bits 0-3 hold the old low bits, bits 4-7 the added high bits.
constexpr DWORD PreampPair(DWORD output, DWORD input) {
    return (output & 3) | ((input & 3) << 2) | ((output >> 2 & 3) << 4) | ((input >> 2 & 3) << 6);
}
inline constexpr DWORD kPreampMax = 0xFF;
constexpr MaximusPreampModel OutputPreamp(DWORD pair) { return static_cast<MaximusPreampModel>((pair & 3) | ((pair >> 4 & 3) << 2)); }
constexpr MaximusPreampModel InputPreamp(DWORD pair) { return static_cast<MaximusPreampModel>((pair >> 2 & 3) | ((pair >> 6 & 3) << 2)); }
// Only well-formed pairs are accepted: both tubes must be existing models.
constexpr bool ValidPreamps(DWORD pair) {
    return pair <= kPreampMax && OutputPreamp(pair) < MAXIMUS_PREAMP_COUNT && InputPreamp(pair) < MAXIMUS_PREAMP_COUNT;
}
static_assert(PreampPair(MAXIMUS_PREAMP_12AT7, MAXIMUS_PREAMP_12AU7) == (2 | 1 << 2), "format of the first four tubes");
static_assert(OutputPreamp(PreampPair(MAXIMUS_PREAMP_300B, MAXIMUS_PREAMP_EL34)) == MAXIMUS_PREAMP_300B &&
              InputPreamp(PreampPair(MAXIMUS_PREAMP_300B, MAXIMUS_PREAMP_EL34)) == MAXIMUS_PREAMP_EL34);
// 0 = original scene; otherwise a grid of 13 azimuths and 9 elevations, in 15 degree steps.
inline constexpr DWORD kSceneMax = 13 * 9;
constexpr DWORD SceneCode(int azimuthIndex, int elevationIndex) { return 1 + elevationIndex * 13 + azimuthIndex; }
constexpr int AzimuthIndex(DWORD code) { return code ? static_cast<int>((code - 1) % 13) : 6; }
constexpr int ElevationIndex(DWORD code) { return code ? static_cast<int>((code - 1) / 13) : 4; }
// Optional DWORD: a missing value reads as 0 (the default), a value above the maximum is rejected.
inline LSTATUS ReadOptionalDword(HKEY key, const wchar_t* name, DWORD maximum, DWORD& out) {
    DWORD value{}, bytes = sizeof(value);
    const auto st = RegGetValueW(key, nullptr, name, RRF_RT_REG_DWORD, nullptr, &value, &bytes);
    if (st == ERROR_FILE_NOT_FOUND) { out = 0; return ERROR_SUCCESS; }
    if (st != ERROR_SUCCESS) return st;
    if (value > maximum) return ERROR_INVALID_DATA;
    out = value;
    return ERROR_SUCCESS;
}

inline LSTATUS ReadPreamps(HKEY key, DWORD& pair) {
    DWORD value = 0;
    const LSTATUS status = ReadOptionalDword(key, kPreampValue, kPreampMax, value);
    if (status != ERROR_SUCCESS) return status;
    if (!ValidPreamps(value)) return ERROR_INVALID_DATA;
    pair = value;
    return ERROR_SUCCESS;
}

// ---- Sound settings -------------------------------------------------------------------------------------------------

// Reads the newest sound format, and falls back to SoundV2 then SoundV1 only when the newer value does not exist;
// an old record is converted in memory and the registry is left as it is. With none of them, the default applies.
inline LSTATUS ReadSound(HKEY key, MaximusSoundSettings& sound) {
    sound = maximus_eq::defaults;
    MaximusSoundSettings stored{};
    DWORD bytes = sizeof(stored);
    LSTATUS status = RegGetValueW(key, nullptr, kSoundValue, RRF_RT_REG_BINARY, nullptr, &stored, &bytes);
    if (status == ERROR_SUCCESS) {
        if (bytes != sizeof(stored) || !maximus_eq::valid(stored)) return ERROR_INVALID_DATA;
        sound = stored;
        return ERROR_SUCCESS;
    }
    if (status != ERROR_FILE_NOT_FOUND) return status;
    maximus_eq::SoundV2 v2{};
    bytes = sizeof(v2);
    status = RegGetValueW(key, nullptr, kSoundV2Value, RRF_RT_REG_BINARY, nullptr, &v2, &bytes);
    if (status == ERROR_SUCCESS)
        return bytes == sizeof(v2) && maximus_eq::upgrade(v2, sound) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
    if (status != ERROR_FILE_NOT_FOUND) return status;
    maximus_eq::LegacySound legacy{};
    bytes = sizeof(legacy);
    status = RegGetValueW(key, nullptr, kLegacySoundValue, RRF_RT_REG_BINARY, nullptr, &legacy, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS; // Older installs: EQ disabled.
    if (status != ERROR_SUCCESS) return status;
    return bytes == sizeof(legacy) && maximus_eq::upgrade(legacy, sound) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}
// ---- Room -----------------------------------------------------------------------------------------------------------

// REG_BINARY: MaximusRoom of the user; absent = the default room. Used by the engine for the "My room" ambience.
inline constexpr wchar_t kRoomValue[] = L"Room";
inline LSTATUS ReadRoom(HKEY key, MaximusRoom& room) {
    room = maximus_room::Default();
    MaximusRoom stored{};
    DWORD bytes = sizeof(stored);
    const LSTATUS status = RegGetValueW(key, nullptr, kRoomValue, RRF_RT_REG_BINARY, nullptr, &stored, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) return status;
    if (bytes != sizeof(stored) || !maximus_room::Valid(stored)) return ERROR_INVALID_DATA;
    room = stored;
    return ERROR_SUCCESS;
}
// REG_BINARY: MaximusRoomLayout, the speaker positions of a multichannel setup. It is checked against the room it
// belongs to; absent = the default layout derived from that room.
inline constexpr wchar_t kRoomLayoutValue[] = L"RoomLayout";
inline LSTATUS ReadRoomLayout(HKEY key, const MaximusRoom& room, MaximusRoomLayout& layout) {
    layout = maximus_room_layout::Default(room);
    MaximusRoomLayout stored{};
    DWORD bytes = sizeof(stored);
    const LSTATUS status = RegGetValueW(key, nullptr, kRoomLayoutValue, RRF_RT_REG_BINARY, nullptr, &stored, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) return status;
    if (bytes != sizeof(stored) || !maximus_room_layout::Valid(stored, room)) return ERROR_INVALID_DATA;
    layout = stored;
    return ERROR_SUCCESS;
}
// ---- Global processing: parametric equalizer and output options ---------------------------------------------------

// REG_BINARY: MaximusParametricEq (Auto EQ); absent = no correction. Global, like the room: not part of a profile.
inline constexpr wchar_t kParametricEqValue[] = L"ParametricEq";
inline LSTATUS ReadParametricEq(HKEY key, MaximusParametricEq& peq) {
    peq = maximus_peq::off;
    MaximusParametricEq stored{};
    DWORD bytes = sizeof(stored);
    const LSTATUS status = RegGetValueW(key, nullptr, kParametricEqValue, RRF_RT_REG_BINARY, nullptr, &stored, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) return status;
    if (bytes != sizeof(stored) || !maximus_peq::valid(stored)) return ERROR_INVALID_DATA;
    peq = stored;
    return ERROR_SUCCESS;
}
// REG_BINARY: MaximusOutputOptions (balance, loudness, mono, swap, limiter ceiling); absent = neutral options.
// Global, like the parametric equalizer: not part of a profile.
inline constexpr wchar_t kOutputOptionsValue[] = L"OutputOptions";
inline LSTATUS ReadOutputOptions(HKEY key, MaximusOutputOptions& options) {
    options = maximus_output::defaults;
    MaximusOutputOptions stored{};
    DWORD bytes = sizeof(stored);
    const LSTATUS status = RegGetValueW(key, nullptr, kOutputOptionsValue, RRF_RT_REG_BINARY, nullptr, &stored, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) return status;
    if (bytes != sizeof(stored) || !maximus_output::valid(stored)) return ERROR_INVALID_DATA;
    options = stored;
    return ERROR_SUCCESS;
}
// ---- Endpoints and defaults -----------------------------------------------------------------------------------------

// REG_MULTI_SZ: lowercase "{...}" GUIDs of the outputs where the effect stays transparent.
inline constexpr wchar_t kDisabledEndpointsValue[] = L"DisabledEndpoints";
// REG_MULTI_SZ: outputs where the Maximus effects stay active but without Maximus spatial sound
// (a Windows Sonic / Dolby / DTS format is chosen, or spatial sound is off).
inline constexpr wchar_t kSpatialOffEndpointsValue[] = L"SpatialOffEndpoints";

inline constexpr unsigned long kDefaultOutputMode = 0; // MAXIMUS_OUTPUT_BINAURAL
inline constexpr unsigned long kDefaultProfile = 1;    // MAXIMUS_PROFILE_IMMERSION

// COM class id of the APO, the same one as CLSID_MaximusAPO in MaximusAPO.h.
inline constexpr wchar_t kApoClsid[] = L"{7D4A3F21-9B8E-4E2A-B41C-6E9F01A2C301}";

}
