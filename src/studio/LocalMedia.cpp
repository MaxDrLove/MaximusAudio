// Implementation of the This computer source (see LocalMedia.h): a recursive directory walk with FindFirstFileEx that
// lists media files by name, size and attributes only. Scan is meant to run on a worker thread; progress callbacks
// are made on that same thread. The helpers in the anonymous namespace work on plain backslash separated strings,
// which keeps the per-entry cost of the walk low on very large drives.
#include "LocalMedia.h"

#include "MediaFormats.h"
#include "StudioCore.h"
#include "UnicodeText.h"

#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <algorithm>
#include <mutex>
#include <optional>
#include <set>

namespace maximus_studio::local {
namespace {

// Case-insensitive equality using the ordinal rules the file system itself uses (no locale, no normalisation).
bool Same(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    return a.empty() || CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// The extension of a file name, without the dot. A name that only starts with a dot has none.
std::wstring_view ExtensionOf(std::wstring_view name) {
    const size_t dot = name.rfind(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || dot + 1 == name.size()) return {};
    return name.substr(dot + 1);
}

// Fast lookup in the set of media extensions without allocating: extensions longer than 8 characters or with a
// non-ASCII character cannot be in the set, so the lowercase copy fits in a small stack buffer.
bool IsMediaExtension(std::wstring_view extension) {
    static const std::set<std::wstring, std::less<>> known(formats::MediaExtensions().begin(), formats::MediaExtensions().end());
    if (extension.empty() || extension.size() > 8) return false;
    wchar_t lower[8];
    for (size_t i = 0; i < extension.size(); ++i) {
        const wchar_t c = extension[i];
        if (c >= 0x80) return false; // every media extension is ASCII
        lower[i] = c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
    }
    return known.find(std::wstring_view(lower, extension.size())) != known.end();
}

// A root is read as "C:" + "\" + name: without a trailing separator ("C:\" becomes "C:").
std::wstring Normal(const std::filesystem::path& path) {
    std::wstring text = path.wstring();
    std::replace(text.begin(), text.end(), L'/', L'\\');
    while (text.size() > 1 && text.back() == L'\\') text.pop_back();
    return text;
}

// The part of a path after the last backslash (the whole text when there is none).
std::wstring_view LastName(std::wstring_view path) {
    const size_t separator = path.rfind(L'\\');
    return separator == std::wstring_view::npos ? path : path.substr(separator + 1);
}

// Deep folders are read with the extended-length prefix: their files are left out, but the folders beside them are not lost.
std::wstring Pattern(const std::wstring& directory) {
    std::wstring pattern = directory + L"\\*";
    if (directory.size() < 240 || directory.starts_with(L"\\\\?\\")) return pattern;
    if (directory.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + pattern.substr(2);
    return L"\\\\?\\" + pattern;
}

// True for a drive letter created with the subst command (or a mapped folder): its DOS device target starts with the
// NT prefix, and listing it would show the same files twice.
bool IsSubstituted(wchar_t letter) {
    const wchar_t drive[3] = {letter, L':', L'\0'};
    wchar_t target[MAX_PATH]{};
    return QueryDosDeviceW(drive, target, MAX_PATH) != 0 && wcsncmp(target, L"\\??\\", 4) == 0;
}

// A path on this computer's disks, not on a network share (no access to the share: only the kind of its root).
bool IsLocal(const std::filesystem::path& path) {
    const std::filesystem::path root = path.root_path();
    if (root.empty()) return false;
    const UINT type = GetDriveTypeW(root.c_str());
    return type != DRIVE_REMOTE && type != DRIVE_NO_ROOT_DIR && type != DRIVE_UNKNOWN;
}

// Path of a shell known folder (Music, Videos and so on), or an empty path. KF_FLAG_DONT_VERIFY makes the call answer
// from the registry without touching the disk, so it never blocks on an unavailable location.
std::filesystem::path KnownFolder(const KNOWNFOLDERID& id) {
    PWSTR text = nullptr;
    std::filesystem::path path;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &text)) && text) path = text;
    CoTaskMemFree(text);
    return path;
}

// The place list is computed once and cached (the drive scan is slow); SetPlacesForTest replaces it.
std::mutex g_placesGuard;
std::optional<std::vector<Place>> g_places;

// One scan: a depth-first walk of each root in order. Single-use object (Run is called once), driven by Scan.
// Files of a folder are reported before its subfolders are entered, and both are sorted in the user's locale order, so
// the list the player shows is stable between runs.
class Search {
public:
    Search(const Options& options, const std::atomic<bool>* cancel, const Progress& progress)
        : options_(options), cancel_(cancel), progress_(progress) {}

    // Walks the roots in order, skipping duplicates (same root given twice), then sends the final progress call.
    Result Run() {
        for (const auto& root : options_.roots) {
            std::wstring text = Normal(root);
            if (text.empty() || std::any_of(roots_.begin(), roots_.end(), [&](const std::wstring& other) { return Same(other, text); })) continue;
            roots_.push_back(std::move(text));
        }
        for (size_t i = 0; i < roots_.size(); ++i) {
            const bool drive = roots_[i].size() == 2 && roots_[i][1] == L':';
            if (!Visit(roots_[i], LastName(roots_[i]), drive, i, 0)) break;
        }
        if (!result_.cancelled) Report(true);
        return std::move(result_);
    }

private:
    // A file that passed the name and size test; check means its first bytes must still confirm it is a video.
    struct Found {
        std::wstring name;
        bool check = false; // .ts or .mts: its first bytes decide
    };

    // Latches the cancel request into the result so every later check agrees.
    bool Cancelled() {
        if (cancel_ && cancel_->load()) result_.cancelled = true;
        return result_.cancelled;
    }

    // Throttled progress: sends only the files added since the previous call, at most once per intervalMs, except the
    // very first batch (so the list fills at once) and the last call.
    void Report(bool last) {
        if (!progress_ || result_.files.size() == reported_) return;
        const ULONGLONG now = GetTickCount64();
        if (!last && sent_ && now - lastReport_ < options_.intervalMs) return; // the first files come at once
        sent_ = true;
        lastReport_ = now;
        const size_t from = reported_;
        reported_ = result_.files.size();
        progress_(result_.files, from);
    }

    // Another root is read for itself, and in its own turn: it is not read twice.
    bool IsOtherRoot(const std::wstring& directory, size_t root) const {
        for (size_t i = 0; i < roots_.size(); ++i)
            if (i != root && Same(roots_[i], directory)) return true;
        return false;
    }

    // Reads one directory: collects its files and subfolders in a single pass over the directory, then adds the files,
    // then recurses. The listing is finished (handle closed) before recursing so deep trees do not hold many open handles.
    // False: the search stops (cancelled, or maxFiles reached).
    bool Visit(const std::wstring& directory, std::wstring_view name, bool driveRoot, size_t root, int depth) {
        if (Cancelled()) return false;
        ++result_.folders;
        WIN32_FIND_DATAW data;
        const HANDLE find = FindFirstFileExW(Pattern(directory).c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                             FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) return true; // refused, gone or a locked volume: nothing to list here
        std::vector<Found> files;
        std::vector<std::wstring> folders;
        do {
            const std::wstring_view entry = data.cFileName;
            if (entry == L"." || entry == L"..") continue;
            const DWORD attributes = data.dwFileAttributes;
            if (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
            if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
                // Junctions, symbolic links and mounted volumes lead to folders read elsewhere (or back to this one); the placeholders of
                // a cloud service are folders like the others.
                const bool link = (attributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                                  (data.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT || data.dwReserved0 == IO_REPARSE_TAG_SYMLINK);
                if (!link && depth < kMaxDepth && !SkipFolder(entry, name, driveRoot)) folders.emplace_back(entry);
                continue;
            }
            const std::uint64_t size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
            const Verdict verdict = Classify(entry, size, options_.minBytes);
            if (verdict == Verdict::Skip || directory.size() + 1 + entry.size() >= MAX_PATH) continue;
            const bool online = (attributes & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) != 0;
            if (verdict == Verdict::Check && online) continue; // reading it would download it
            files.push_back({std::wstring(entry), verdict == Verdict::Check});
        } while (FindNextFileW(find, &data));
        FindClose(find);

        std::sort(files.begin(), files.end(), [](const Found& a, const Found& b) { return text::CompareNames(a.name, b.name) < 0; });
        for (const Found& file : files) {
            if (result_.files.size() >= options_.maxFiles) {
                result_.truncated = true;
                return false;
            }
            std::filesystem::path path = directory + L'\\' + file.name;
            if (file.check && !IsTransportStream(path)) continue;
            result_.files.push_back(std::move(path));
        }
        Report(false);

        std::sort(folders.begin(), folders.end(), [](const std::wstring& a, const std::wstring& b) { return text::CompareNames(a, b) < 0; });
        for (const std::wstring& folder : folders) {
            const std::wstring child = directory + L'\\' + folder;
            if (IsOtherRoot(child, root)) continue;
            if (!Visit(child, folder, false, root, depth + 1)) return false;
        }
        return true;
    }

    const Options& options_;
    const std::atomic<bool>* cancel_;
    const Progress& progress_;
    std::vector<std::wstring> roots_;
    Result result_;
    size_t reported_ = 0;
    bool sent_ = false;
    ULONGLONG lastReport_ = 0;
};

} // namespace

// Decides from the name and size alone (see Verdict in LocalMedia.h). TypeScript sources also end in ts, so a ts or
// mts file is only a candidate above kMinTransportBytes and then its first bytes decide.
Verdict Classify(std::wstring_view name, std::uint64_t size, std::uint64_t minBytes) {
    const std::wstring_view extension = ExtensionOf(name);
    if (!IsMediaExtension(extension) || size < minBytes) return Verdict::Skip;
    if (Same(extension, L"ts") || Same(extension, L"mts")) return size >= kMinTransportBytes ? Verdict::Check : Verdict::Skip;
    return Verdict::List;
}

// Three sync bytes in a row at the packet size is the test: a packet is 188 bytes, 192 with a 4 byte time code in front
// (M2TS camera files, so the first sync is at offset 4) or 204 with error correction bytes appended.
bool LooksLikeTransportStream(const unsigned char* bytes, size_t size) {
    const auto repeats = [&](size_t first, size_t packet) {
        for (size_t i = 0; i < 3; ++i)
            if (!bytes || first + i * packet >= size || bytes[first + i * packet] != 0x47) return false;
        return true;
    };
    return repeats(0, 188) || repeats(4, 192) || repeats(0, 204);
}

// Reads the first 512 bytes (enough for three 188 byte packets). The sharing flags let it open files that another
// program, for example a recorder, still has open.
bool IsTransportStream(const std::filesystem::path& file) {
    const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    unsigned char block[512]{};
    DWORD read = 0;
    const BOOL ok = ReadFile(handle, block, sizeof(block), &read, nullptr);
    CloseHandle(handle);
    return ok && LooksLikeTransportStream(block, read);
}

// Matching is by folder name only. The first list is skipped at any depth, the second one only directly under a drive
// root, where the name really is the system folder and not a user folder that happens to share it.
bool SkipFolder(std::wstring_view name, std::wstring_view parent, bool driveRoot) {
    static constexpr std::wstring_view everywhere[] = {L"$Recycle.Bin", L"System Volume Information", L"$WinREAgent", L"Windows.old",
                                                       L"WindowsApps",  L"AppData",                   L"node_modules", L".git"};
    static constexpr std::wstring_view atRoot[] = {L"Windows", L"Program Files", L"Program Files (x86)", L"ProgramData", L"Recovery"};
    if (std::any_of(std::begin(everywhere), std::end(everywhere), [&](std::wstring_view skipped) { return Same(name, skipped); })) return true;
    if (driveRoot && std::any_of(std::begin(atRoot), std::end(atRoot), [&](std::wstring_view skipped) { return Same(name, skipped); })) return true;
    return Same(parent, L"steamapps") && Same(name, L"common"); // the installed games, not the soundtracks of steamapps\music
}

// Builds the list once and caches it. Order: the whole computer entry, the user folders that exist on a local disk, then
// each fixed drive that is ready, so the choice list always starts with the most useful places.
std::vector<Place> Places() {
    {
        const std::scoped_lock hold(g_placesGuard);
        if (g_places) return *g_places;
    }
    std::vector<Place> places;
    places.push_back({Place::Kind::Computer, Tr(L"Entire computer"), {}});
    struct Folder {
        const KNOWNFOLDERID* id;
        const wchar_t* name;
    };
    const Folder folders[] = {{&FOLDERID_Music, TrNoop(L"Music")},         {&FOLDERID_Videos, TrNoop(L"Videos")},
                              {&FOLDERID_Downloads, TrNoop(L"Downloads")}, {&FOLDERID_Desktop, TrNoop(L"Desktop")},
                              {&FOLDERID_Documents, TrNoop(L"Documents")}, {&FOLDERID_Pictures, TrNoop(L"Pictures")}};
    // No dialog for a drive that is not ready, and none of these calls waits for a share: remote folders are not "on this computer".
    DWORD previousMode = 0;
    const bool modeSet = SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &previousMode) != 0;
    for (const Folder& folder : folders) {
        std::filesystem::path path = KnownFolder(*folder.id);
        if (path.empty() || !IsLocal(path)) continue;
        std::error_code error;
        if (!std::filesystem::is_directory(path, error)) continue;
        const std::wstring key = Normal(path);
        if (std::any_of(places.begin(), places.end(), [&](const Place& place) { return place.kind == Place::Kind::Folder && Same(Normal(place.path), key); })) continue;
        places.push_back({Place::Kind::Folder, Tr(folder.name), std::move(path)});
    }
    // The buffer holds consecutive zero terminated drive roots (C:, then D:, and so on) ending with an extra zero.
    wchar_t buffer[512]{};
    const DWORD length = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(buffer) - 1), buffer);
    for (const wchar_t* root = buffer; length && length < std::size(buffer) && *root; root += wcslen(root) + 1) {
        if (GetDriveTypeW(root) != DRIVE_FIXED || IsSubstituted(root[0])) continue;
        wchar_t label[MAX_PATH + 1]{};
        if (!GetVolumeInformationW(root, label, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0)) continue; // locked or not ready
        std::wstring name(root, 2);
        name += L" \u2014 ";
        name += label[0] ? std::wstring(label) : std::wstring(Tr(L"Local disk"));
        places.push_back({Place::Kind::Drive, std::move(name), root});
    }
    if (modeSet) SetThreadErrorMode(previousMode, nullptr);
    return places;
}

std::vector<std::filesystem::path> Roots(const std::vector<Place>& places, size_t choice) {
    std::vector<std::filesystem::path> roots;
    if (choice >= places.size()) return roots;
    if (places[choice].kind != Place::Kind::Computer) {
        roots.push_back(places[choice].path);
        return roots;
    }
    for (const Place& place : places)
        if (place.kind == Place::Kind::Folder && IsLocal(place.path)) roots.push_back(place.path);
    for (const Place& place : places)
        if (place.kind == Place::Kind::Drive) roots.push_back(place.path);
    return roots;
}

// Test hook: the lock protects the cache that Places fills.
void SetPlacesForTest(std::vector<Place> places) {
    const std::scoped_lock hold(g_placesGuard);
    if (places.empty()) g_places.reset();
    else g_places = std::move(places);
}

Result Scan(const Options& options, const std::atomic<bool>* cancel, const Progress& progress) {
    return Search(options, cancel, progress).Run();
}

} // namespace maximus_studio::local
