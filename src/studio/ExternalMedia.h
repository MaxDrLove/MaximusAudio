#pragma once
// Removable and optical media support for the studio player: lists ready drives and scans one for media files.
// Drives() is cheap and safe on the UI thread; Scan() walks a directory tree and belongs on a worker thread
// (it can be stopped through the cancel flag). Used by the Player page (PlayerPage.cpp), not by the audio engine.
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

namespace maximus_studio::external {

struct Drive {
    std::wstring root; // "E:\"
    std::wstring label;
    bool optical = false;
};
// Removable and optical media that are ready. Audio CDs (.cda) are not supported; a data DVD or Blu-ray is read like a folder.
std::vector<Drive> Drives();
std::wstring DriveName(const Drive& drive); // "E: — Removable drive"

constexpr int kMaxDepth = 6;
constexpr size_t kMaxFiles = 5000;
struct ScanResult {
    std::vector<std::filesystem::path> files; // sorted by path
    bool truncated = false;                   // kMaxFiles reached
};
// Media files under root (depth kMaxDepth); hidden and system folders are skipped. `cancel` can interrupt the scan.
ScanResult Scan(const std::filesystem::path& root, const std::atomic<bool>* cancel = nullptr);

} // namespace maximus_studio::external
