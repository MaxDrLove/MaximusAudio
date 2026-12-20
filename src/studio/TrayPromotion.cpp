// TrayPromotion.cpp - Windows 11 tray icon promotion helper for the studio.
// Windows 11 keeps a per-application record under HKCU Control Panel NotifyIconSettings; this file
// finds the record that belongs to the running executable and flips its IsPromoted flag so the
// studio icon shows on the taskbar instead of the overflow flyout. Plain registry I/O, no UI;
// call it from the UI thread right after the tray icon has been created.
#include "StudioCore.h"

#include <shlobj.h>

namespace maximus_studio {
namespace {

// Explorer stores known folders as "{FOLDERID}\rest\of\path" (e.g. Program Files).
std::wstring ExpandKnownFolder(const std::wstring& path) {
    if (path.size() < 39 || path[0] != L'{' || path[37] != L'}') return path;
    GUID folderId{};
    if (FAILED(IIDFromString(path.substr(0, 38).c_str(), &folderId))) return path;
    PWSTR folder = nullptr;
    if (FAILED(SHGetKnownFolderPath(folderId, KF_FLAG_DONT_VERIFY, nullptr, &folder))) return path;
    std::wstring expanded = std::wstring(folder) + path.substr(38);
    CoTaskMemFree(folder);
    return expanded;
}

} // namespace

// Windows 11 hides new tray icons in the overflow menu. Promote ours to the taskbar once; an existing
// IsPromoted value is the user's own choice and is left alone.
bool PromoteNotifyIcon() {
    wchar_t module[1024]{};
    const DWORD length = GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
    if (length == 0 || length >= ARRAYSIZE(module)) return false;

    HKEY root = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_ENUMERATE_SUB_KEYS, &root) !=
        ERROR_SUCCESS) {
        return false;
    }
    bool promoted = false;
    for (DWORD index = 0;; ++index) {
        wchar_t name[256]{};
        DWORD nameLength = ARRAYSIZE(name);
        const LSTATUS status = RegEnumKeyExW(root, index, name, &nameLength, nullptr, nullptr, nullptr, nullptr);
        if (status == ERROR_NO_MORE_ITEMS) break;
        if (status != ERROR_SUCCESS) continue;
        HKEY key = nullptr;
        if (RegOpenKeyExW(root, name, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS) continue;
        wchar_t path[1024]{};
        DWORD size = sizeof(path) - sizeof(wchar_t);
        DWORD type = 0;
        if (RegQueryValueExW(key, L"ExecutablePath", nullptr, &type, reinterpret_cast<BYTE*>(path), &size) ==
                ERROR_SUCCESS &&
            type == REG_SZ && _wcsicmp(ExpandKnownFolder(path).c_str(), module) == 0) {
            DWORD value = 0;
            DWORD valueSize = sizeof(value);
            if (RegQueryValueExW(key, L"IsPromoted", nullptr, nullptr, reinterpret_cast<BYTE*>(&value), &valueSize) ==
                ERROR_FILE_NOT_FOUND) {
                value = 1;
                if (RegSetValueExW(key, L"IsPromoted", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value),
                                   sizeof(value)) == ERROR_SUCCESS) {
                    promoted = true;
                }
            }
        }
        RegCloseKey(key);
    }
    RegCloseKey(root);
    return promoted;
}

} // namespace maximus_studio
