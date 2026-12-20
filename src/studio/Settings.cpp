// Persistent settings of the studio and the effect, kept in the registry.
//   - Machine settings (HKLM, 64-bit view, kKeyPath): what the Maximus effect itself reads: output mode, profile, the
//     sound/EQ record, the 3D scene, the room, the parametric EQ and the per-output on/off lists. Writing them needs
//     administrator rights; the studio writes them through the transactional helper below so the effect never sees a
//     half-written scene.
//   - User settings (HKCU): the named compositions (profiles) and a user copy of the room, the Auto EQ and the output
//     options, which RestoreDefaultComposition publishes again after a reinstall wiped the machine copy.
// Also here: GUID helpers and the user-visible labels of output modes, profiles, rooms and spatial selections.
// All functions are synchronous registry calls and return LSTATUS codes; they can be called from any thread.
#include "StudioCore.h"

#include "MaximusSettings.h"
#include <ktmw32.h>

#include <objbase.h>

#include <algorithm>
#include <cwctype>

namespace maximus_studio {

// ---- Text and GUID helpers ----

// Lower-cases with the Windows locale tables (CharLowerBuffW), so accented letters fold too.
std::wstring ToLower(std::wstring_view text) {
    std::wstring result(text);
    if (!result.empty()) CharLowerBuffW(result.data(), static_cast<DWORD>(result.size()));
    return result;
}

bool ContainsNoCase(std::wstring_view text, std::wstring_view part) {
    return part.empty() || ToLower(text).find(ToLower(part)) != std::wstring::npos;
}

// Canonical {guid} in lower case. Accepts a bare GUID, a braced one, or a longer text (such as an endpoint id) from
// which the last braced part is taken; returns an empty string if no valid GUID is found.
std::wstring NormalizeGuid(std::wstring_view text) {
    while (!text.empty() && std::iswspace(text.front())) text.remove_prefix(1);
    while (!text.empty() && std::iswspace(text.back())) text.remove_suffix(1);
    std::wstring candidate;
    const size_t open = text.rfind(L'{');
    if (open == std::wstring_view::npos) {
        candidate = L"{" + std::wstring(text) + L"}";
    } else {
        const size_t close = text.find(L'}', open);
        if (close == std::wstring_view::npos) return {};
        candidate.assign(text.substr(open, close - open + 1));
    }
    GUID guid{};
    if (candidate.size() != 38 || FAILED(IIDFromString(candidate.c_str(), &guid))) return {};
    wchar_t canonical[40]{};
    if (StringFromGUID2(guid, canonical, 40) == 0) return {};
    return ToLower(canonical);
}

bool IsNullGuid(std::wstring_view text) {
    const std::wstring guid = NormalizeGuid(text);
    return guid.empty() || guid == kSpatialOff;
}

// Two GUIDs are the same if both are valid and equal after normalization (invalid never equals anything).
bool SameGuid(std::wstring_view a, std::wstring_view b) {
    const std::wstring left = NormalizeGuid(a);
    return !left.empty() && left == NormalizeGuid(b);
}

namespace {

// ---- Machine settings: low-level registry helpers (HKLM, 64-bit view) ----

// KEY_WOW64_64KEY: always address the 64-bit registry view, where the effect looks for its settings.
LSTATUS OpenSettingsKey(REGSAM access, HKEY& key) {
    return RegOpenKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0, access | KEY_WOW64_64KEY, &key);
}

// Leaves target untouched unless the value exists, is a REG_DWORD of the right size and is below `count`
// (an enum range), so a damaged value falls back to the default.
void ReadDword(HKEY key, const wchar_t* name, DWORD count, DWORD& target) {
    DWORD value = 0, size = sizeof(value), type = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(&value), &size) == ERROR_SUCCESS &&
        type == REG_DWORD && size == sizeof(value) && value < count) {
        target = value;
    }
}

// Reads a REG_MULTI_SZ of GUIDs (output lists). Values over 64 KiB or of another type are ignored; entries are
// normalized and de-duplicated. The buffer has spare zero characters so that unterminated data cannot overrun it.
std::vector<std::wstring> ReadGuidList(HKEY key, const wchar_t* name) {
    std::vector<std::wstring> list;
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS || type != REG_MULTI_SZ ||
        bytes == 0 || bytes > 64 * 1024) {
        return list;
    }
    std::vector<wchar_t> buffer(bytes / sizeof(wchar_t) + 2, L'\0');
    DWORD size = bytes;
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(buffer.data()), &size) != ERROR_SUCCESS ||
        type != REG_MULTI_SZ) {
        return list;
    }
    for (const wchar_t* entry = buffer.data(); *entry; entry += wcslen(entry) + 1) {
        std::wstring guid = NormalizeGuid(entry);
        if (!guid.empty() && std::find(list.begin(), list.end(), guid) == list.end()) list.push_back(std::move(guid));
    }
    return list;
}

LSTATUS WriteDword(const wchar_t* name, DWORD value) {
    HKEY key = nullptr;
    LSTATUS status = OpenSettingsKey(KEY_SET_VALUE, key);
    if (status != ERROR_SUCCESS) return status;
    status = RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
    return status;
}

// Invalid GUIDs are dropped and duplicates removed before a list is written.
std::vector<std::wstring> NormalizedList(const std::vector<std::wstring>& ids) {
    std::vector<std::wstring> list;
    for (const std::wstring& id : ids) {
        std::wstring guid = NormalizeGuid(id);
        if (!guid.empty() && std::find(list.begin(), list.end(), guid) == list.end()) list.push_back(std::move(guid));
    }
    return list;
}

// REG_MULTI_SZ ends with an extra terminator; an empty list is stored as two terminators (a valid empty multi-string).
LSTATUS WriteGuidList(HKEY key, const wchar_t* name, const std::vector<std::wstring>& list) {
    std::wstring data;
    for (const std::wstring& item : list) data.append(item).push_back(L'\0');
    data.push_back(L'\0');
    if (list.empty()) data.push_back(L'\0');
    return RegSetValueExW(key, name, 0, REG_MULTI_SZ, reinterpret_cast<const BYTE*>(data.data()),
                          static_cast<DWORD>(data.size() * sizeof(wchar_t)));
}

bool HasValue(HKEY key, const wchar_t* name) {
    return RegQueryValueExW(key, name, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

// Adds (listed = true) or removes an output from one of the per-output lists. The machine settings are restored first
// (they may be empty after a reinstall) and the default profile is refreshed afterwards.
LSTATUS UpdateGuidList(const wchar_t* name, const std::wstring& endpointGuid, bool listed) {
    const std::wstring guid = NormalizeGuid(endpointGuid);
    if (guid.empty()) return ERROR_INVALID_PARAMETER;
    RestoreDefaultComposition();
    HKEY key = nullptr;
    LSTATUS status = OpenSettingsKey(KEY_QUERY_VALUE | KEY_SET_VALUE, key);
    if (status != ERROR_SUCCESS) return status;
    std::vector<std::wstring> list = ReadGuidList(key, name);
    const auto found = std::find(list.begin(), list.end(), guid);
    if ((found != list.end()) != listed) {
        if (listed) list.push_back(guid);
        else list.erase(found);
        status = WriteGuidList(key, name, list);
    }
    RegCloseKey(key);
    if (status == ERROR_SUCCESS) SyncDefaultComposition();
    return status;
}

bool Listed(const std::vector<std::wstring>& list, const std::wstring& endpointGuid) {
    const std::wstring guid = NormalizeGuid(endpointGuid);
    return std::find(list.begin(), list.end(), guid) != list.end();
}
}

// ---- Active settings (what the effect reads now) ----

// Output mode, profile and the two output lists; any missing value keeps its default.
LSTATUS ReadSettings(Settings& settings) {
    settings = Settings{maximus_settings::kDefaultOutputMode, maximus_settings::kDefaultProfile, {}, {}};
    HKEY key = nullptr;
    const LSTATUS status = OpenSettingsKey(KEY_QUERY_VALUE, key);
    if (status != ERROR_SUCCESS) return status;
    ReadDword(key, maximus_settings::kOutputModeValue, kOutputModeCount, settings.outputMode);
    ReadDword(key, maximus_settings::kProfileValue, kProfileCount, settings.profile);
    settings.disabledEndpoints = ReadGuidList(key, maximus_settings::kDisabledEndpointsValue);
    settings.spatialOffEndpoints = ReadGuidList(key, maximus_settings::kSpatialOffEndpointsValue);
    RegCloseKey(key);
    return ERROR_SUCCESS;
}

// Writers that change one machine value follow the same order: restore the machine copy if it is empty, write the
// value, then mirror the result into the default profile.
LSTATUS WriteOutputMode(DWORD mode) {
    if (mode >= kOutputModeCount) return ERROR_INVALID_PARAMETER;
    RestoreDefaultComposition();
    const LSTATUS status = WriteDword(maximus_settings::kOutputModeValue, mode);
    if (!status) SyncDefaultComposition();
    return status;
}

LSTATUS WriteProfile(DWORD profile) {
    if (profile >= kProfileCount) return ERROR_INVALID_PARAMETER;
    RestoreDefaultComposition();
    const LSTATUS status = WriteDword(maximus_settings::kProfileValue, profile);
    if (!status) SyncDefaultComposition();
    return status;
}

// Switches only the equalizer flag of the current scene, keeping everything else.
LSTATUS SetEqualizerEnabled(bool enabled) {
    RestoreDefaultComposition();
    Composition scene;
    LSTATUS st = ReadComposition(scene);
    if (st) return st;
    scene.sound.eq.enabled = enabled;
    return ApplyComposition(scene);
}

// Reads the whole active scene; `scene` is only replaced when everything was read, so a failure leaves it intact.
LSTATUS ReadComposition(Composition& scene) {
    HKEY key = nullptr;
    LSTATUS status = OpenSettingsKey(KEY_QUERY_VALUE, key);
    if (status != ERROR_SUCCESS) return status;
    Composition read{};
    ReadDword(key, maximus_settings::kOutputModeValue, kOutputModeCount, read.mode);
    ReadDword(key, maximus_settings::kProfileValue, kProfileCount, read.profile);
    status = maximus_settings::ReadSound(key, read.sound);
    if (!status) status = maximus_settings::ReadOptionalDword(key, maximus_settings::kSceneValue, maximus_settings::kSceneMax, read.scene3d);
    if (!status) status = maximus_settings::ReadPreamps(key, read.preamps);
    read.endpointsKnown = true;
    read.disabledEndpoints = ReadGuidList(key, maximus_settings::kDisabledEndpointsValue);
    read.spatialOffEndpoints = ReadGuidList(key, maximus_settings::kSpatialOffEndpointsValue);
    RegCloseKey(key);
    if (status == ERROR_SUCCESS) scene = std::move(read);
    return status;
}

namespace {
// ---- Compositions: named profiles stored per user ----

// CompositionsV4\<name>: Scene value (SceneRecord) and output lists. V1 to V3: one binary value per profile with the
// old 3-band EQ, converted on read and removed on the next save.
constexpr wchar_t kCompositions[] = L"Software\\MaximusAudio\\CompositionsV4";
constexpr wchar_t kSceneRecordValue[] = L"Scene";
// Binary layout of a stored scene. It is written as raw bytes, so the field order and sizes must never change; the
// template parameter lets the same layout describe the older sound block (SoundV2) when reading.
template<class Sound> struct SceneRecord {
    DWORD mode, profile;
    Sound sound;
    DWORD scene3d, preamps;
};
// Record of the V1 to V3 stores. Older versions are shorter: V2 has no preamps and V1 has neither the 3D scene nor
// the preamps, so `bytes` below is the size to expect for each store.
struct LegacyRecord {
    DWORD mode, profile;
    maximus_eq::LegacySound sound;
    DWORD scene3d, preamps;
};
struct LegacyStore { const wchar_t* path; DWORD bytes; };
constexpr LegacyStore kLegacyStores[] = {
    {L"Software\\MaximusAudio\\CompositionsV3", sizeof(LegacyRecord)},
    {L"Software\\MaximusAudio\\CompositionsV2", offsetof(LegacyRecord, preamps)},
    {L"Software\\MaximusAudio\\CompositionsV1", offsetof(LegacyRecord, scene3d)},
};

// A composition is acceptable only if every field is inside its enum or bit range.
bool ValidScene(const Composition& scene) {
    return scene.mode < kOutputModeCount && scene.profile < kProfileCount && maximus_eq::valid(scene.sound) &&
           scene.scene3d <= maximus_settings::kSceneMax && maximus_settings::ValidPreamps(scene.preamps);
}
// The name becomes a registry subkey: at most 64 characters, not blank, and no backslash (which would nest keys).
bool ValidName(const std::wstring& name) {
    return !name.empty() && name.size() <= 64 && name.find_first_not_of(L" \t") != std::wstring::npos &&
           name.find(L'\\') == std::wstring::npos;
}
std::wstring CompositionPath(const std::wstring& name) { return std::wstring(kCompositions) + L"\\" + name; }

// Looks the name up in the V3, V2 and V1 stores, newest first, and upgrades the sound block to the current layout.
// ERROR_FILE_NOT_FOUND means the name exists in none of them.
LSTATUS LoadLegacyComposition(const std::wstring& name, Composition& scene) {
    for (const LegacyStore& store : kLegacyStores) {
        LegacyRecord record{};
        DWORD bytes = sizeof(record);
        const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER, store.path, name.c_str(), RRF_RT_REG_BINARY, nullptr, &record, &bytes);
        if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) continue;
        if (st != ERROR_SUCCESS) return st;
        if (bytes != store.bytes || !maximus_eq::upgrade(record.sound, scene.sound)) return ERROR_INVALID_DATA;
        scene.mode = record.mode;
        scene.profile = record.profile;
        scene.scene3d = record.scene3d;
        scene.preamps = record.preamps;
        return ERROR_SUCCESS;
    }
    return ERROR_FILE_NOT_FOUND;
}

// One KTM transaction: the composition appears whole or not at all.
// `write` receives the open key and returns its status; `create` selects create-or-open versus open-existing.
template<class Write> LSTATUS Transacted(HKEY root, const wchar_t* path, bool create, REGSAM access, Write&& write) {
    HANDLE tx = CreateTransaction(nullptr, nullptr, 0, 0, 0, 0, nullptr);
    HKEY key = nullptr;
    LSTATUS st = tx == INVALID_HANDLE_VALUE ? ERROR_RM_NOT_ACTIVE
                 : create ? RegCreateKeyTransactedW(root, path, 0, nullptr, 0, access, nullptr, &key, nullptr, tx, nullptr)
                          : RegOpenKeyTransactedW(root, path, 0, access, &key, tx, nullptr);
    const bool atomic = st == ERROR_SUCCESS;
    if (!atomic) { // transactions unavailable (application hive, KTM disabled): plain write, same result otherwise
        st = create ? RegCreateKeyExW(root, path, 0, nullptr, 0, access, nullptr, &key, nullptr)
                    : RegOpenKeyExW(root, path, 0, access, &key);
    }
    if (st == ERROR_SUCCESS) {
        st = write(key);
        RegCloseKey(key);
        if (atomic && !st && !CommitTransaction(tx)) st = GetLastError();
    }
    if (tx != INVALID_HANDLE_VALUE) CloseHandle(tx);
    return st;
}
}

// Publishes a scene to the machine settings in one transaction (so the effect never reloads a half-written scene),
// removes the obsolete sound values, then copies the result into the default profile. `defaultSaved` reports that
// last copy separately, because its failure does not undo the applied settings.
LSTATUS ApplyComposition(const Composition& scene, LSTATUS* defaultSaved) {
    if (defaultSaved) *defaultSaved = ERROR_INVALID_PARAMETER;
    if (!ValidScene(scene)) return ERROR_INVALID_PARAMETER;
    const LSTATUS st = Transacted(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, false, KEY_SET_VALUE | KEY_WOW64_64KEY, [&](HKEY key) {
        const auto dword = [key](const wchar_t* name, const DWORD& value) {
            return RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
        };
        LSTATUS result = dword(maximus_settings::kOutputModeValue, scene.mode);
        if (!result) result = dword(maximus_settings::kProfileValue, scene.profile);
        if (!result) result = RegSetValueExW(key, maximus_settings::kSoundValue, 0, REG_BINARY,
                                             reinterpret_cast<const BYTE*>(&scene.sound), sizeof(scene.sound));
        if (!result) result = dword(maximus_settings::kSceneValue, scene.scene3d);
        if (!result) result = dword(maximus_settings::kPreampValue, scene.preamps);
        if (!result && scene.endpointsKnown) {
            result = WriteGuidList(key, maximus_settings::kDisabledEndpointsValue, NormalizedList(scene.disabledEndpoints));
            if (!result) result = WriteGuidList(key, maximus_settings::kSpatialOffEndpointsValue, NormalizedList(scene.spatialOffEndpoints));
        }
        for (const wchar_t* old : {maximus_settings::kSoundV2Value, maximus_settings::kLegacySoundValue}) {
            if (result) break;
            const LSTATUS legacy = RegDeleteValueW(key, old);
            if (legacy != ERROR_FILE_NOT_FOUND) result = legacy;
        }
        return result;
    });
    const LSTATUS saved = st == ERROR_SUCCESS ? SyncDefaultComposition() : st;
    if (defaultSaved) *defaultSaved = saved;
    return st;
}

// Names of all saved profiles: V4 subkeys plus the value names of the older stores, without case-insensitive duplicates.
LSTATUS ListCompositions(std::vector<std::wstring>& names) {
    names.clear();
    const auto add = [&](const wchar_t* name, DWORD length) {
        if (length && length <= 64 && std::none_of(names.begin(), names.end(), [&](const auto& n) { return !_wcsicmp(n.c_str(), name); }))
            names.emplace_back(name, length);
    };
    HKEY key = nullptr;
    LSTATUS st = RegOpenKeyExW(HKEY_CURRENT_USER, kCompositions, 0, KEY_ENUMERATE_SUB_KEYS, &key);
    if (st == ERROR_SUCCESS) {
        for (DWORD i = 0;; ++i) {
            wchar_t name[256];
            DWORD length = ARRAYSIZE(name);
            st = RegEnumKeyExW(key, i, name, &length, nullptr, nullptr, nullptr, nullptr);
            if (st != ERROR_SUCCESS) break;
            add(name, length);
        }
        RegCloseKey(key);
        if (st != ERROR_NO_MORE_ITEMS) return st;
    } else if (st != ERROR_FILE_NOT_FOUND) {
        return st;
    }
    for (const LegacyStore& store : kLegacyStores) {
        st = RegOpenKeyExW(HKEY_CURRENT_USER, store.path, 0, KEY_QUERY_VALUE, &key);
        if (st == ERROR_FILE_NOT_FOUND) continue;
        if (st != ERROR_SUCCESS) return st;
        for (DWORD i = 0;; ++i) {
            wchar_t name[256];
            DWORD length = ARRAYSIZE(name);
            st = RegEnumValueW(key, i, name, &length, nullptr, nullptr, nullptr, nullptr);
            if (st != ERROR_SUCCESS) break;
            add(name, length);
        }
        RegCloseKey(key);
        if (st != ERROR_NO_MORE_ITEMS) return st;
    }
    return ERROR_SUCCESS;
}

// Saves under HKCU\...\CompositionsV4 in one transaction. A scene without known per-output lists (draft or old
// profile) borrows the live lists so that the profile is complete; saving removes the name from the older stores.
LSTATUS SaveComposition(const std::wstring& name, const Composition& scene) {
    if (!ValidName(name) || !ValidScene(scene)) return ERROR_INVALID_PARAMETER;
    Composition stored = scene;
    if (!stored.endpointsKnown) {
        Composition live;
        if (ReadComposition(live) == ERROR_SUCCESS) {
            stored.disabledEndpoints = std::move(live.disabledEndpoints);
            stored.spatialOffEndpoints = std::move(live.spatialOffEndpoints);
            stored.endpointsKnown = true;
        }
    }
    const SceneRecord<MaximusSoundSettings> record{stored.mode, stored.profile, stored.sound, stored.scene3d, stored.preamps};
    const LSTATUS st = Transacted(HKEY_CURRENT_USER, CompositionPath(name).c_str(), true, KEY_SET_VALUE, [&](HKEY key) {
        LSTATUS result = RegSetValueExW(key, kSceneRecordValue, 0, REG_BINARY, reinterpret_cast<const BYTE*>(&record), sizeof(record));
        if (!result && stored.endpointsKnown) {
            result = WriteGuidList(key, maximus_settings::kDisabledEndpointsValue, NormalizedList(stored.disabledEndpoints));
            if (!result) result = WriteGuidList(key, maximus_settings::kSpatialOffEndpointsValue, NormalizedList(stored.spatialOffEndpoints));
        } else if (!result) {
            RegDeleteValueW(key, maximus_settings::kDisabledEndpointsValue);
            RegDeleteValueW(key, maximus_settings::kSpatialOffEndpointsValue);
        }
        return result;
    });
    if (st == ERROR_SUCCESS)
        for (const LegacyStore& store : kLegacyStores) RegDeleteKeyValueW(HKEY_CURRENT_USER, store.path, name.c_str());
    return st;
}

// Deletes the profile from the V4 store and the older ones; the default profile cannot be deleted. ERROR_FILE_NOT_FOUND
// if it existed nowhere.
LSTATUS DeleteComposition(const std::wstring& name) {
    if (!ValidName(name) || CompareStringOrdinal(name.c_str(), -1, kDefaultComposition, -1, TRUE) == CSTR_EQUAL)
        return ERROR_INVALID_PARAMETER;
    const auto missing = [](LSTATUS st) { return st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND; };
    bool found = false;
    LSTATUS st = RegDeleteTreeW(HKEY_CURRENT_USER, CompositionPath(name).c_str());
    if (st == ERROR_SUCCESS) found = true;
    else if (!missing(st)) return st;
    for (const LegacyStore& store : kLegacyStores) {
        st = RegDeleteKeyValueW(HKEY_CURRENT_USER, store.path, name.c_str());
        if (st == ERROR_SUCCESS) found = true;
        else if (!missing(st)) return st;
    }
    return found ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND;
}

// Loads a profile: the V4 subkey first (a record the size of SoundV2 is upgraded on the fly), else the older
// stores. A profile without both output lists is flagged endpointsKnown = false so that applying it keeps them.
LSTATUS LoadComposition(const std::wstring& name, Composition& scene) {
    if (!ValidName(name)) return ERROR_INVALID_PARAMETER;
    Composition read{};
    HKEY key = nullptr;
    LSTATUS st = RegOpenKeyExW(HKEY_CURRENT_USER, CompositionPath(name).c_str(), 0, KEY_QUERY_VALUE, &key);
    if (st == ERROR_SUCCESS) {
        SceneRecord<MaximusSoundSettings> record{};
        SceneRecord<maximus_eq::SoundV2> old{};
        DWORD bytes = sizeof(record);
        st = RegGetValueW(key, nullptr, kSceneRecordValue, RRF_RT_REG_BINARY, nullptr, &record, &bytes);
        if (st == ERROR_SUCCESS && bytes == sizeof(old)) {
            std::memcpy(&old, &record, sizeof(old));
            record = {old.mode, old.profile, {}, old.scene3d, old.preamps};
            if (!maximus_eq::upgrade(old.sound, record.sound)) st = ERROR_INVALID_DATA;
        } else if (st == ERROR_FILE_NOT_FOUND || (st == ERROR_SUCCESS && bytes != sizeof(record))) {
            st = ERROR_INVALID_DATA;
        }
        if (st == ERROR_SUCCESS) {
            read.mode = record.mode;
            read.profile = record.profile;
            read.sound = record.sound;
            read.scene3d = record.scene3d;
            read.preamps = record.preamps;
            read.endpointsKnown = HasValue(key, maximus_settings::kDisabledEndpointsValue) &&
                                  HasValue(key, maximus_settings::kSpatialOffEndpointsValue);
            if (read.endpointsKnown) {
                read.disabledEndpoints = ReadGuidList(key, maximus_settings::kDisabledEndpointsValue);
                read.spatialOffEndpoints = ReadGuidList(key, maximus_settings::kSpatialOffEndpointsValue);
            }
        }
        RegCloseKey(key);
    } else if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) {
        st = LoadLegacyComposition(name, read);
    }
    if (st != ERROR_SUCCESS) return st;
    if (!ValidScene(read)) return ERROR_INVALID_DATA;
    scene = std::move(read);
    return ERROR_SUCCESS;
}

// Copies the active settings into the default profile, which therefore always mirrors the last write.
LSTATUS SyncDefaultComposition() {
    Composition live;
    const LSTATUS st = ReadComposition(live);
    return st ? st : SaveComposition(kDefaultComposition, live);
}

// ---- Global settings: one value stored twice (machine copy for the effect, user copy that survives reinstalls) ----

namespace {
// The user's copy of a global value (the room, the Auto EQ) sits in the key of the other studio preferences; the machine
// copy is the one the effect reads (same key and rights as the rest of the sound settings).
constexpr wchar_t kUserKey[] = L"Software\\MaximusAudio\\Studio";

// Only a value with the exact size that `usable` accepts counts; anything else is the same as no value. `sanitize` then
// gives the nearest valid record, so a hand-edited or damaged value never reaches the caller as an error.
template<class T> struct GlobalSetting {
    const wchar_t* name;
    bool (*usable)(const T&);
    void (*sanitize)(T&);
    T (*fallback)();

    bool ReadStored(HKEY root, const wchar_t* path, T& value) const {
        T stored{};
        DWORD bytes = sizeof(stored);
        if (RegGetValueW(root, path, name, RRF_RT_REG_BINARY, nullptr, &stored, &bytes) != ERROR_SUCCESS ||
            bytes != sizeof(stored) || !usable(stored)) {
            return false;
        }
        sanitize(stored);
        value = stored;
        return true;
    }

    bool ReadMachine(T& value) const {
        HKEY key = nullptr;
        if (OpenSettingsKey(KEY_QUERY_VALUE, key) != ERROR_SUCCESS) return false;
        const bool found = ReadStored(key, nullptr, value);
        RegCloseKey(key);
        return found;
    }

    bool ReadUser(T& value) const { return ReadStored(HKEY_CURRENT_USER, kUserKey, value); }

    LSTATUS Store(HKEY root, const wchar_t* path, bool create, REGSAM access, const T& value) const {
        return Transacted(root, path, create, access, [this, &value](HKEY key) {
            return RegSetValueExW(key, name, 0, REG_BINARY, reinterpret_cast<const BYTE*>(&value), sizeof(value));
        });
    }

    // Machine copy first, then the user copy; falls back to the defaults (ERROR_FILE_NOT_FOUND) when neither is usable.
    LSTATUS Read(T& value) const {
        if (ReadMachine(value) || ReadUser(value)) return ERROR_SUCCESS;
        value = fallback();
        return ERROR_FILE_NOT_FOUND;
    }

    // The machine key may not exist (effects pack not installed) or may be read-only for this user: those machine
    // statuses are not fatal while the user copy is saved, and are returned afterwards so the caller can warn.
    LSTATUS Write(T stored) const {
        sanitize(stored);
        const LSTATUS machine = Store(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, false, KEY_SET_VALUE | KEY_WOW64_64KEY, stored);
        if (machine != ERROR_SUCCESS && machine != ERROR_FILE_NOT_FOUND && machine != ERROR_PATH_NOT_FOUND) return machine;
        const LSTATUS user = Store(HKEY_CURRENT_USER, kUserKey, true, KEY_SET_VALUE, stored);
        return user != ERROR_SUCCESS ? user : machine;
    }

    // A reinstall (or a first run after the installer) leaves the machine copy empty: publishes the user's copy again.
    void Restore() const {
        T machine, user;
        if (!ReadMachine(machine) && ReadUser(user))
            Store(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, false, KEY_SET_VALUE | KEY_WOW64_64KEY, user);
    }
};

const GlobalSetting<MaximusRoom> kRoomSetting{
    maximus_settings::kRoomValue, [](const MaximusRoom& room) { return room.version == MAXIMUS_ROOM_VERSION; },
    maximus_room::Sanitize, maximus_room::Default};

const GlobalSetting<MaximusParametricEq> kEqSetting{
    maximus_settings::kParametricEqValue, [](const MaximusParametricEq& eq) { return maximus_peq::valid(eq); },
    maximus_peq::sanitize, [] { return maximus_peq::off; }};

// Any record of the right size is usable: sanitize clamps a hand-edited value to the nearest valid one.
const GlobalSetting<MaximusOutputOptions> kOutputSetting{
    maximus_settings::kOutputOptionsValue, [](const MaximusOutputOptions&) { return true; }, maximus_output::sanitize,
    [] { return maximus_output::defaults; }};

// The room layout (positions of the speakers of a multichannel setup) is validated against the current room, which
// is why it is not a GlobalSetting; it follows the same machine copy, user copy and restore scheme.
struct RoomLayoutSetting {
    bool ReadStored(HKEY root, const wchar_t* path, const MaximusRoom& room, MaximusRoomLayout& layout) const {
        MaximusRoomLayout stored{};
        DWORD bytes = sizeof(stored);
        if (RegGetValueW(root, path, maximus_settings::kRoomLayoutValue, RRF_RT_REG_BINARY, nullptr, &stored, &bytes) != ERROR_SUCCESS ||
            bytes != sizeof(stored) || !maximus_room_layout::Valid(stored, room)) return false;
        layout = stored;
        return true;
    }

    bool ReadMachine(const MaximusRoom& room, MaximusRoomLayout& layout) const {
        HKEY key = nullptr;
        if (OpenSettingsKey(KEY_QUERY_VALUE, key) != ERROR_SUCCESS) return false;
        const bool found = ReadStored(key, nullptr, room, layout);
        RegCloseKey(key);
        return found;
    }

    bool ReadUser(const MaximusRoom& room, MaximusRoomLayout& layout) const {
        return ReadStored(HKEY_CURRENT_USER, kUserKey, room, layout);
    }

    LSTATUS Store(HKEY root, const wchar_t* path, bool create, REGSAM access, const MaximusRoomLayout& layout) const {
        return Transacted(root, path, create, access, [&layout](HKEY key) {
            return RegSetValueExW(key, maximus_settings::kRoomLayoutValue, 0, REG_BINARY,
                                  reinterpret_cast<const BYTE*>(&layout), sizeof(layout));
        });
    }

    LSTATUS Read(MaximusRoomLayout& layout) const {
        MaximusRoom room{};
        const LSTATUS roomStatus = kRoomSetting.Read(room);
        if (roomStatus != ERROR_SUCCESS && roomStatus != ERROR_FILE_NOT_FOUND) return roomStatus;
        if (ReadMachine(room, layout) || ReadUser(room, layout)) return ERROR_SUCCESS;
        layout = maximus_room_layout::Default(room);
        return ERROR_FILE_NOT_FOUND;
    }

    LSTATUS Write(MaximusRoomLayout layout) const {
        MaximusRoom room{};
        const LSTATUS roomStatus = kRoomSetting.Read(room);
        if (roomStatus != ERROR_SUCCESS && roomStatus != ERROR_FILE_NOT_FOUND) return roomStatus;
        maximus_room_layout::Sanitize(layout, room);
        const LSTATUS machine = Store(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, false,
                                      KEY_SET_VALUE | KEY_WOW64_64KEY, layout);
        if (machine != ERROR_SUCCESS && machine != ERROR_FILE_NOT_FOUND && machine != ERROR_PATH_NOT_FOUND) return machine;
        const LSTATUS user = Store(HKEY_CURRENT_USER, kUserKey, true, KEY_SET_VALUE, layout);
        return user != ERROR_SUCCESS ? user : machine;
    }

    void Restore() const {
        MaximusRoom room{};
        const LSTATUS roomStatus = kRoomSetting.Read(room);
        if (roomStatus != ERROR_SUCCESS && roomStatus != ERROR_FILE_NOT_FOUND) return;
        MaximusRoomLayout machine{}, user{};
        if (!ReadMachine(room, machine) && ReadUser(room, user))
            Store(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, false, KEY_SET_VALUE | KEY_WOW64_64KEY, user);
    }
};

const RoomLayoutSetting kRoomLayoutSetting{};
}

// Public accessors of the global settings.
LSTATUS ReadRoom(MaximusRoom& room) { return kRoomSetting.Read(room); }

LSTATUS WriteRoom(const MaximusRoom& room) { return kRoomSetting.Write(room); }

LSTATUS ReadRoomLayout(MaximusRoomLayout& layout) { return kRoomLayoutSetting.Read(layout); }

LSTATUS WriteRoomLayout(const MaximusRoomLayout& layout) { return kRoomLayoutSetting.Write(layout); }

LSTATUS ReadParametricEq(MaximusParametricEq& eq) { return kEqSetting.Read(eq); }

LSTATUS WriteParametricEq(const MaximusParametricEq& eq) { return kEqSetting.Write(eq); }

LSTATUS ReadOutputOptions(MaximusOutputOptions& options) { return kOutputSetting.Read(options); }

LSTATUS WriteOutputOptions(const MaximusOutputOptions& options) { return kOutputSetting.Write(options); }

// Called before every machine write: if the effect never had its sound value written (first run, reinstall) the
// default profile is applied, and the user copies of the room, layout, EQ and output options are republished.
LSTATUS RestoreDefaultComposition() {
    HKEY key = nullptr;
    LSTATUS st = OpenSettingsKey(KEY_QUERY_VALUE, key);
    if (st != ERROR_SUCCESS) return st;
    const bool written = HasValue(key, maximus_settings::kSoundValue) || HasValue(key, maximus_settings::kSoundV2Value) ||
                         HasValue(key, maximus_settings::kLegacySoundValue);
    RegCloseKey(key);
    kRoomSetting.Restore();
    kRoomLayoutSetting.Restore();
    kEqSetting.Restore();
    kOutputSetting.Restore();
    if (written) return ERROR_SUCCESS;
    Composition saved;
    st = LoadComposition(kDefaultComposition, saved);
    if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) return ERROR_SUCCESS;
    return st ? st : ApplyComposition(saved);
}

// The lists hold the outputs where a feature is turned OFF, so enabling means removing the GUID from the list.
LSTATUS SetMaximusEnabled(const std::wstring& endpointGuid, bool enabled) {
    return UpdateGuidList(maximus_settings::kDisabledEndpointsValue, endpointGuid, !enabled);
}

bool IsMaximusEnabled(const Settings& settings, const std::wstring& endpointGuid) {
    return !Listed(settings.disabledEndpoints, endpointGuid);
}

LSTATUS SetSpatialEnabled(const std::wstring& endpointGuid, bool enabled) {
    return UpdateGuidList(maximus_settings::kSpatialOffEndpointsValue, endpointGuid, !enabled);
}

bool IsSpatialEnabled(const Settings& settings, const std::wstring& endpointGuid) {
    return !Listed(settings.spatialOffEndpoints, endpointGuid);
}

// ---- User-visible texts and parsing ----

// Message shown after a save attempt; the wording depends on whether the studio runs as a Store package (effects pack)
// or as a classic install.
std::wstring SettingsErrorText(LSTATUS status) {
    switch (status) {
    case ERROR_SUCCESS: return Tr(L"Settings saved.");
    case ERROR_FILE_NOT_FOUND:
        return RunningPackaged()
                   ? Tr(L"The Maximus Audio effects pack is not installed. Install it as administrator to save the equalizer and effects.")
                   : Tr(L"Maximus Audio settings not found. Reinstall the software with .\\MaximusAudio.ps1 Install.");
    case ERROR_ACCESS_DENIED:
        return RunningPackaged()
                   ? Tr(L"Access to the Maximus Audio effects pack settings was denied. Reinstall the pack as administrator.")
                   : Tr(L"Access to Maximus Audio settings was denied. Reinstall the software with .\\MaximusAudio.ps1 Install.");
    default: return TrFormat(L"Unable to save settings (error %ld).", static_cast<long>(status));
    }
}

const wchar_t* OutputModeLabel(DWORD mode) {
    // Same order as OutputModeKey, OutputModeHint and MAXIMUS_OUTPUT_*.
    static constexpr const wchar_t* labels[] = {
        TrNoop(L"Headphones (binaural)"), TrNoop(L"Speakers"), TrNoop(L"Transaural (two close speakers)"),
        TrNoop(L"Headphones (crossfeed)"), TrNoop(L"Soundbar or TV"), TrNoop(L"Laptop speakers"),
        TrNoop(L"Car (driver seat)"), TrNoop(L"Mono (one speaker)")};
    static_assert(std::size(labels) == kOutputModeCount);
    return mode < kOutputModeCount ? Tr(labels[mode]) : L"?";
}

const wchar_t* OutputModeKey(DWORD mode) {
    static constexpr const wchar_t* keys[] = {L"binaural", L"speakers", L"transaural", L"crossfeed",
                                               L"soundbar", L"laptop", L"car", L"mono"};
    static_assert(std::size(keys) == kOutputModeCount);
    return mode < kOutputModeCount ? keys[mode] : L"?";
}

const wchar_t* OutputModeHint(DWORD mode) {
    static constexpr const wchar_t* hints[] = {
        TrNoop(L"3D sound on headphones"), TrNoop(L"Plain stereo for speakers"),
        TrNoop(L"Close speakers, crosstalk cancelled"), TrNoop(L"Natural headphone blend, no 3D"),
        TrNoop(L"Wide stage, dialogue stays centered"), TrNoop(L"Small speakers: bass and widening"),
        TrNoop(L"Stage centered on the driver"), TrNoop(L"One speaker: mono mix, clear voices")};
    static_assert(std::size(hints) == kOutputModeCount);
    return mode < kOutputModeCount ? Tr(hints[mode]) : L"";
}

// Command line value: the stable key, the numeric index, or headphones as an alias of binaural (case-insensitive).
bool ParseOutputMode(std::wstring_view text, DWORD& mode) {
    const std::wstring wanted = ToLower(text);
    if (wanted == L"headphones") {
        mode = MAXIMUS_OUTPUT_BINAURAL;
        return true;
    }
    for (DWORD index = 0; index < kOutputModeCount; ++index) {
        if (wanted == OutputModeKey(index) || wanted == std::to_wstring(index)) {
            mode = index;
            return true;
        }
    }
    return false;
}

const wchar_t* AmbienceLabel(DWORD ambience) {
    // Same order as MAXIMUS_AMBIENCE_*.
    static constexpr const wchar_t* labels[] = {
        TrNoop(L"Match audio profile"), TrNoop(L"Studio"), TrNoop(L"Living room"), TrNoop(L"Concert hall"),
        TrNoop(L"Cathedral"), TrNoop(L"Jazz club"), TrNoop(L"Cinema"), TrNoop(L"Open air"),
        TrNoop(L"Bathroom"), TrNoop(L"Car interior"), TrNoop(L"Stadium"), TrNoop(L"My room")};
    static_assert(std::size(labels) == kAmbienceCount);
    return ambience < kAmbienceCount ? Tr(labels[ambience]) : L"?";
}

const wchar_t* RoomPresetLabel(int preset) {
    // Same order as maximus_room::Preset.
    static constexpr const wchar_t* labels[] = {
        TrNoop(L"Desk"), TrNoop(L"Bedroom"), TrNoop(L"Living room"), TrNoop(L"Home theater"),
        TrNoop(L"Studio control room"), TrNoop(L"Large hall")};
    static_assert(std::size(labels) == maximus_room::kPresetCount);
    return preset >= 0 && preset < maximus_room::kPresetCount ? Tr(labels[preset]) : L"?";
}

const wchar_t* RoomMaterialLabel(int material) {
    // Same order as maximus_room::Material.
    static constexpr const wchar_t* labels[] = {
        TrNoop(L"Concrete"), TrNoop(L"Plaster"), TrNoop(L"Wood"), TrNoop(L"Glass"),
        TrNoop(L"Carpet"), TrNoop(L"Curtains"), TrNoop(L"Acoustic panels")};
    static_assert(std::size(labels) == maximus_room::kMaterialCount);
    return material >= 0 && material < maximus_room::kMaterialCount ? Tr(labels[material]) : L"?";
}

const wchar_t* ProfileLabel(DWORD profile) {
    // Same order as ProfileKey and MAXIMUS_PROFILE_*.
    static constexpr const wchar_t* labels[] = {
        TrNoop(L"Fidelity"), TrNoop(L"Immersion"), TrNoop(L"Competitive"), TrNoop(L"Dialogue"),
        TrNoop(L"Night"), TrNoop(L"Music"), TrNoop(L"Cinema"), TrNoop(L"Gaming"),
        TrNoop(L"Podcast"), TrNoop(L"Concert"), TrNoop(L"GOD")};
    static_assert(std::size(labels) == kProfileCount);
    return profile < kProfileCount ? Tr(labels[profile]) : L"?";
}

// Stable, untranslated key of each profile, in the same order as ProfileLabel.
const wchar_t* ProfileKey(DWORD profile) {
    static constexpr const wchar_t* keys[] = {L"fidelity", L"immersion", L"competitive", L"dialogue", L"night",
                                               L"music", L"cinema", L"game", L"podcast", L"concert", L"god"};
    return profile < kProfileCount ? keys[profile] : L"?";
}

// ---- Spatial sound selection ----

// Decides what the user must still do for Maximus 3D on an output: nothing, turn on the Windows enhancements, pick the
// pack in the enhancements list, or no path exists (pack missing or unsupported).
MaximusSpatialSetup SpatialSetupFor(const Endpoint& endpoint) {
    if (endpoint.hasMaximusPath())
        return endpoint.sysFxDisabled ? MaximusSpatialSetup::EnableEnhancements : MaximusSpatialSetup::Ready;
    return endpoint.pack.state == PackState::NotSelected ? MaximusSpatialSetup::ChoosePack : MaximusSpatialSetup::NoPath;
}

std::wstring SpatialSetupHint(const Endpoint& endpoint) {
    switch (SpatialSetupFor(endpoint)) {
    case MaximusSpatialSetup::ChoosePack: return Tr(L"Choose “Maximus Audio” in the Audio enhancements list.");
    case MaximusSpatialSetup::EnableEnhancements: return Tr(L"Turn on audio enhancements in this output's Windows properties.");
    case MaximusSpatialSetup::NoPath:
        if (endpoint.pack.state == PackState::Unavailable)
            return TrFormat(L"Maximus pack: %ls.", PackDescription(endpoint.pack).c_str());
        return Tr(L"Install Maximus Audio Effects or choose an output that supports the pack.");
    default: return {};
    }
}

// A Windows format wins when one is set as default; otherwise Maximus 3D counts only if it can really run (setup Ready)
// and is neither disabled nor switched off for spatial sound on this output.
Selection CurrentSelection(const Endpoint& endpoint, const Settings& settings, const SpatialInfo& spatial) {
    if (!spatial.defaultFormat.empty()) return {SelectionKind::WindowsFormat, spatial.defaultFormat};
    if (SpatialSetupFor(endpoint) == MaximusSpatialSetup::Ready && IsMaximusEnabled(settings, endpoint.guid) &&
        IsSpatialEnabled(settings, endpoint.guid)) {
        return {SelectionKind::Maximus, {}};
    }
    return {SelectionKind::Off, {}};
}

std::wstring SelectionLabel(const Selection& selection) {
    switch (selection.kind) {
    case SelectionKind::Maximus: return L"Maximus 3D";
    case SelectionKind::WindowsFormat: return SpatialFormatLabel(selection.format);
    default: return Tr(L"Off");
    }
}
}
