#pragma once
// The "This computer" source of the Player: the music and videos stored on the local drives. File-system code only, no
// window: the Player runs Scan on a worker thread and shows the files as they come. Nothing is read from the files
// (names, sizes and attributes only, except the first bytes of a .ts or .mts that may be a video), and nothing is kept
// on disk.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::local {

constexpr size_t kMaxFiles = 30000;                    // listed files, under the 32767 items of a list box
constexpr std::uint64_t kMinBytes = 100 * 1024;        // below, a file is a sound of a program or a short clip, not a piece of music
constexpr std::uint64_t kMinTransportBytes = 1u << 20; // .ts and .mts also name TypeScript sources: a video is bigger
constexpr int kMaxDepth = 48;

// One choice of the place list: the entire computer, a folder of the user, or a drive.
struct Place {
    enum class Kind { Computer, Folder, Drive } kind = Kind::Computer;
    std::wstring name;          // as listed (translated; a drive: "C: — Windows")
    std::filesystem::path path; // the folder searched; empty for the entire computer
};
// The entire computer, the folders of the user that exist (Music, Videos, Downloads, Desktop, Documents, Pictures), then the
// fixed drives. Removable media and discs belong to the External media source.
std::vector<Place> Places();
// What a choice searches. The entire computer is the user's folders first, so that their files come at once, then every
// drive; a folder met again while a drive is read is skipped.
std::vector<std::filesystem::path> Roots(const std::vector<Place>& places, size_t choice);
// Tests give a prepared tree instead of the folders and drives of Windows; an empty list brings the real ones back.
void SetPlacesForTest(std::vector<Place> places);

// What is done with a file, from its name and size alone. Check: a .ts or .mts big enough to be a video, to read first.
enum class Verdict { Skip, List, Check };
Verdict Classify(std::wstring_view name, std::uint64_t size, std::uint64_t minBytes = kMinBytes);
// MPEG transport stream: the sync byte 0x47 comes back every 188 bytes (192 with a time code, 204 with error correction).
bool LooksLikeTransportStream(const unsigned char* bytes, size_t size);
bool IsTransportStream(const std::filesystem::path& file);
// Folders that are never entered: the recycle bin, application data, program and system folders, development folders and
// the games of Steam. `parent` is the name of the folder that holds it; `driveRoot`: that folder is the root of a drive.
bool SkipFolder(std::wstring_view name, std::wstring_view parent, bool driveRoot);

struct Options {
    std::vector<std::filesystem::path> roots; // searched in this order
    size_t maxFiles = kMaxFiles;
    std::uint64_t minBytes = kMinBytes;
    unsigned intervalMs = 400; // progress: shortest time between two calls
};
struct Result {
    std::vector<std::filesystem::path> files; // search order: each root, folder after folder, names in the order of the user's locale
    bool truncated = false;                   // maxFiles reached
    bool cancelled = false;
    size_t folders = 0;                       // folders read
};
// files[from..] is new since the previous call; the last call comes before Scan returns. It runs on the thread of Scan.
using Progress = std::function<void(const std::vector<std::filesystem::path>& files, size_t from)>;
// Hidden and system files and folders, links to other folders (junctions, symbolic links) and paths that Windows programs
// cannot open (260 characters or more) are left out. `cancel` can interrupt the search.
Result Scan(const Options& options, const std::atomic<bool>* cancel = nullptr, const Progress& progress = {});

} // namespace maximus_studio::local
