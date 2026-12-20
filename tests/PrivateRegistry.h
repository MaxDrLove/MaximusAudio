#pragma once
// Test helper: the private registry root used by every test binary that must not touch the real registry (AutoEqTest,
// ProxyTest, RoomTest and, through IsolatedRun.h, the window tests). No command line switch: a test declares a
// PrivateHive, calls Open, then installs the root with RegOverridePredefKey (IsolatedRun.h shows the whole sequence).
#include <windows.h>
#include <filesystem>
#include <string>

// A registry root for one test process. Preferred: a scratch subtree of the real HKCU (full registry semantics: key
// security, transactions), deleted on close. When HKCU is read-only (sandboxed runs) it is an application hive file of
// the temp folder instead. Once installed with RegOverridePredefKey it replaces HKLM or HKCU for the whole process: a
// test never reads or writes the real audio settings. A killed run only leaves its own key or file, named after its
// process id.
class PrivateHive {
public:
    PrivateHive() = default;
    PrivateHive(const PrivateHive&) = delete;
    PrivateHive& operator=(const PrivateHive&) = delete;
    ~PrivateHive() { Close(); }

    // Creates the root called name (for example machine or user) and returns its key, or null when neither the HKCU
    // subtree nor the hive file could be created. The process id in the names keeps parallel CTest runs apart.
    HKEY Open(const wchar_t* name) {
        const std::wstring subtree = L"Software\\MaximusAudioTest-" + std::to_wstring(GetCurrentProcessId());
        if (RegCreateKeyExW(HKEY_CURRENT_USER, (subtree + L"\\" + name).c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr,
                            &root_, nullptr) == ERROR_SUCCESS) {
            subtree_ = subtree;
            return root_;
        }
        root_ = nullptr;
        std::error_code ignored;
        file_ = std::filesystem::temp_directory_path(ignored) /
                (L"maximus-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + name + L".hiv");
        Remove();
        if (RegLoadAppKeyW(file_.c_str(), &root_, KEY_ALL_ACCESS, 0, 0) != ERROR_SUCCESS) root_ = nullptr;
        return root_;
    }
    HKEY Root() const { return root_; }

    // Deletes the scratch subtree or the hive files; also called by the destructor, so an early return cannot leak them.
    void Close() {
        if (root_) RegCloseKey(root_);
        root_ = nullptr;
        if (!subtree_.empty()) RegDeleteTreeW(HKEY_CURRENT_USER, subtree_.c_str());
        subtree_.clear();
        Remove();
    }

private:
    // Removes the hive file and the two transaction logs Windows keeps next to it (.LOG1 and .LOG2).
    void Remove() const {
        if (file_.empty()) return;
        std::error_code ignored;
        for (const wchar_t* suffix : {L"", L".LOG1", L".LOG2"}) std::filesystem::remove(file_.wstring() + suffix, ignored);
    }

    std::filesystem::path file_;
    std::wstring subtree_;
    HKEY root_ = nullptr;
};
