// Implementation of the removable and optical media helpers declared in ExternalMedia.h.
#include "ExternalMedia.h"

#include "MediaFormats.h"
#include "StudioCore.h"

#include <algorithm>

namespace maximus_studio::external {

// Only removable drives and optical drives that currently hold a readable volume are listed: GetVolumeInformationW
// fails for an empty tray or an unreadable disc, which also hides audio CDs (no file system).
std::vector<Drive> Drives() {
    std::vector<Drive> drives;
    // No "no disk in drive" dialog for an empty optical drive.
    const UINT previous = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    wchar_t buffer[512]{};
    const DWORD length = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(buffer) - 1), buffer);
    for (const wchar_t* root = buffer; length && length < std::size(buffer) && *root; root += wcslen(root) + 1) {
        const UINT type = GetDriveTypeW(root);
        if (type != DRIVE_REMOVABLE && type != DRIVE_CDROM) continue;
        wchar_t name[MAX_PATH + 1]{};
        if (!GetVolumeInformationW(root, name, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0)) continue; // no media
        drives.push_back({root, name, type == DRIVE_CDROM});
    }
    SetErrorMode(previous);
    return drives;
}

// Label for the drive picker: the drive letter, then the volume label or a generic type when the label is empty.
std::wstring DriveName(const Drive& drive) {
    std::wstring letter = drive.root;
    while (!letter.empty() && letter.back() == L'\\') letter.pop_back();
    const std::wstring label = drive.label.empty() ? (drive.optical ? Tr(L"Optical disc") : Tr(L"Removable drive")) : drive.label;
    return letter + L" \u2014 " + label;
}

// Recursive walk below `root`. Directories that are hidden or system, or already at the depth limit, are not entered
// (the same attributes also hide matching files). Reaching kMaxFiles stops the scan and flags the result as truncated.
// Access-denied folders are skipped silently; the result is sorted so the list order is stable between scans.
ScanResult Scan(const std::filesystem::path& root, const std::atomic<bool>* cancel) {
    namespace fs = std::filesystem;
    ScanResult result;
    std::error_code error;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, error), end;
    for (; !error && it != end; it.increment(error)) {
        if (cancel && cancel->load()) break;
        const DWORD attributes = GetFileAttributesW(it->path().c_str());
        const bool hidden = attributes != INVALID_FILE_ATTRIBUTES && (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM));
        std::error_code kind;
        if (it->is_directory(kind)) {
            if (hidden || it.depth() + 1 >= kMaxDepth) it.disable_recursion_pending();
            continue;
        }
        if (hidden || !formats::IsMediaFile(it->path())) continue;
        if (result.files.size() == kMaxFiles) {
            result.truncated = true;
            break;
        }
        result.files.push_back(it->path());
    }
    std::sort(result.files.begin(), result.files.end());
    return result;
}

} // namespace maximus_studio::external
