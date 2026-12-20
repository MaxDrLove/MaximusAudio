#pragma once
// No bundled decoder: playback uses what Windows decodes (Media Foundation). Patented or optional formats come from
// Microsoft Store extensions, flagged in Settings. Only Inspect queries Windows; the rest is pure.
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::formats {

// Offered in the open dialog and searched on external media (lowercase, no dot).
const std::vector<std::wstring>& MediaExtensions();
bool IsMediaFile(const std::filesystem::path& path);
bool IsVideoExtension(std::wstring_view extension);
// Lists that ParsePlaylist (MediaLinks.h) reads, and the same as file dialog patterns ("*.m3u;*.m3u8;...").
const std::vector<std::wstring>& PlaylistExtensions();
std::wstring PlaylistPatterns();
std::wstring OpenFileFilter();

struct Codec {
    std::wstring name;
    bool video = false;
    bool available = false;
    bool hardware = false;
    std::wstring storeId; // Microsoft Store extension that adds it, if missing
    std::wstring storeName;
};
struct Display {
    std::wstring name;
    int width = 0, height = 0;
    bool hdr = false; // HDR on in Windows (ST.2084 color space)
    float maxNits = 0.0f;
};
struct Report {
    std::vector<Codec> codecs;
    std::vector<std::wstring> containers, missingContainers; // extensions with / without a Media Foundation file handler
    std::vector<Display> displays;
};
Report Inspect();
std::wstring Describe(const Report& report); // multi-line text in the UI language
std::wstring StoreUri(std::wstring_view productId);

} // namespace maximus_studio::formats
