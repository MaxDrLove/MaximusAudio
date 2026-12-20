// Offline test of the "This computer" source of the Player: which files are listed (extension, size, hidden, a .ts that is
// not a video), which folders are never entered, the order of the list, junction loops, deep and long paths, names in every
// script, the progress calls, cancellation, the limit, the places and their roots, and a real search of this computer.
#include <windows.h>

#include "LocalMedia.h"
#include "MediaFormats.h"
#include "Network.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace formats = maximus_studio::formats;
namespace local = maximus_studio::local;
namespace net = maximus_studio::net;

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
}

void Expect(bool ok, const char* what, const std::wstring& got) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s (got: %s)\n", what, net::WideToUtf8(got).c_str());
    ++g_failures;
}

constexpr size_t kKiB = 1024;

std::string Zeros(size_t bytes) { return std::string(bytes, '\0'); }

// What a TypeScript file looks like: text, which is no transport stream.
std::string TypeScript(size_t bytes) {
    std::string text;
    while (text.size() < bytes) text += "export const answer: number = 42;\n";
    text.resize(bytes);
    return text;
}

// `packets` packets of `packet` bytes, each with the sync byte at `offset`.
std::string TransportStream(size_t bytes, size_t packet, size_t offset) {
    std::string data(bytes, '\x11');
    for (size_t at = offset; at < bytes; at += packet) data[at] = 'G';
    return data;
}

// Every level in turn: std::filesystem does not always accept the extended-length paths of the deep test trees.
void MakeDirectories(const fs::path& directory) {
    const std::wstring text = directory.wstring();
    const size_t start = text.starts_with(L"\\\\?\\") ? 7 : 3;
    for (size_t at = text.find(L'\\', start); at != std::wstring::npos; at = text.find(L'\\', at + 1)) CreateDirectoryW(text.substr(0, at).c_str(), nullptr);
    CreateDirectoryW(text.c_str(), nullptr);
}

fs::path Extended(const fs::path& path) { return fs::path(L"\\\\?\\" + path.wstring()); }

void Remove(const fs::path& folder) {
    std::error_code ignored;
    fs::remove_all(Extended(folder), ignored);
    if (GetFileAttributesW(Extended(folder).c_str()) == INVALID_FILE_ATTRIBUTES) return;
    std::wstring command = L"cmd.exe /c rd /s /q \"" + Extended(folder).wstring() + L"\" >nul 2>nul";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) return;
    WaitForSingleObject(process.hProcess, 15000);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
}

bool Make(const fs::path& file, const std::string& content) {
    MakeDirectories(file.parent_path());
    const HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    for (size_t done = 0; ok && done < content.size();) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(content.size() - done, 1u << 20));
        ok = WriteFile(handle, content.data() + done, chunk, &written, nullptr) && written == chunk;
        done += written;
    }
    CloseHandle(handle);
    return ok;
}

void Hide(const fs::path& path) { SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_HIDDEN | GetFileAttributesW(path.c_str())); }

// A junction is made by mklink, which needs no privilege: a folder that leads back to its own parent.
bool Junction(const fs::path& link, const fs::path& target) {
    std::wstring command = L"cmd.exe /c mklink /J \"" + link.wstring() + L"\" \"" + target.wstring() + L"\" >nul 2>nul";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) return false;
    WaitForSingleObject(process.hProcess, 15000);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    const DWORD attributes = GetFileAttributesW(link.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

std::wstring Rel(const fs::path& root, const fs::path& file) {
    const std::wstring text = file.wstring(), base = root.wstring();
    return text.size() > base.size() + 1 && text.starts_with(base) ? text.substr(base.size() + 1) : text;
}

std::vector<std::wstring> Relative(const fs::path& root, const std::vector<fs::path>& files) {
    std::vector<std::wstring> names;
    for (const fs::path& file : files) names.push_back(Rel(root, file));
    return names;
}

std::wstring Joined(const std::vector<std::wstring>& names) {
    std::wstring all;
    for (const std::wstring& name : names) all += (all.empty() ? L"" : L" | ") + name;
    return all;
}

bool Ascii(const std::wstring& text) {
    return std::all_of(text.begin(), text.end(), [](wchar_t c) { return c < 0x80; });
}

local::Options Search(std::vector<fs::path> roots) {
    local::Options options;
    options.roots = std::move(roots);
    return options;
}

void TestRules() {
    using local::Classify;
    using local::Verdict;
    const std::uint64_t big = 200 * kKiB;
    Check(Classify(L"song.mp3", big) == Verdict::List && Classify(L"SONG.MP3", big) == Verdict::List && Classify(L"a.b.c.flac", big) == Verdict::List,
          "Classify: a media extension in any case is listed");
    Check(Classify(L"song.mp3", 100 * kKiB - 1) == Verdict::Skip && Classify(L"song.mp3", 100 * kKiB) == Verdict::List &&
              Classify(L"song.mp3", 0) == Verdict::Skip && Classify(L"song.mp3", 1, 1) == Verdict::List,
          "Classify: under 100 KB is skipped, 100 KB is listed, and the limit can be changed");
    Check(Classify(L"notes.txt", big) == Verdict::Skip && Classify(L"noext", big) == Verdict::Skip && Classify(L".mp3", big) == Verdict::Skip &&
              Classify(L"song.", big) == Verdict::Skip && Classify(L"", big) == Verdict::Skip && Classify(L"song.mp3x", big) == Verdict::Skip &&
              Classify(L"song.xmp3", big) == Verdict::Skip && Classify(L"song.mp\uFF13", big) == Verdict::Skip && Classify(L"song.\u00E9", big) == Verdict::Skip,
          "Classify: no extension, a name that is only an extension, another extension, a lookalike: skipped");
    Check(Classify(L"a.m3u", big) == Verdict::Skip && Classify(L"a.m3u8", big) == Verdict::Skip && Classify(L"a.pls", big) == Verdict::Skip &&
              Classify(L"a.jpg", big) == Verdict::Skip && Classify(L"a.exe", big) == Verdict::Skip && Classify(L"a.dll", big) == Verdict::Skip,
          "Classify: playlists, pictures and programs are not media files");
    Check(Classify(L"a.ts", 5u << 20) == Verdict::Check && Classify(L"A.TS", 5u << 20) == Verdict::Check && Classify(L"a.mts", 5u << 20) == Verdict::Check &&
              Classify(L"a.ts", 500 * kKiB) == Verdict::Skip && Classify(L"a.ts", (1u << 20) - 1) == Verdict::Skip &&
              Classify(L"a.ts", 1u << 20) == Verdict::Check && Classify(L"a.m2ts", big) == Verdict::List && Classify(L"a.m2t", big) == Verdict::List,
          "Classify: a .ts or .mts is read only from 1 MB up; .m2ts and .m2t are always videos");
    // The list of extensions of the player is the one that is searched, in every case.
    for (const std::wstring& extension : formats::MediaExtensions()) {
        const bool ambiguous = extension == L"ts" || extension == L"mts";
        const local::Verdict expected = ambiguous ? Verdict::Check : Verdict::List;
        std::wstring upper = extension;
        for (wchar_t& c : upper) c = static_cast<wchar_t>(towupper(c));
        Expect(Classify(L"x." + extension, 5u << 20) == expected && Classify(L"X." + upper, 5u << 20) == expected,
               "Classify: every extension of the player is searched", extension);
    }
    Check(local::SkipFolder(L"$Recycle.Bin", L"D:", true) && local::SkipFolder(L"$RECYCLE.BIN", L"x", false) &&
              local::SkipFolder(L"System Volume Information", L"D:", true) && local::SkipFolder(L"AppData", L"me", false) &&
              local::SkipFolder(L"appdata", L"me", false) && local::SkipFolder(L"node_modules", L"p", false) && local::SkipFolder(L".git", L"p", false) &&
              local::SkipFolder(L"$WinREAgent", L"C:", true) && local::SkipFolder(L"Windows.old", L"C:", true) &&
              local::SkipFolder(L"WindowsApps", L"Program Files", false),
          "SkipFolder: recycle bin, application data, development and system folders, at any depth");
    Check(local::SkipFolder(L"Windows", L"C:", true) && local::SkipFolder(L"Program Files", L"C:", true) &&
              local::SkipFolder(L"Program Files (x86)", L"D:", true) && local::SkipFolder(L"ProgramData", L"C:", true) &&
              local::SkipFolder(L"Recovery", L"C:", true) && !local::SkipFolder(L"Windows", L"Videos", false) &&
              !local::SkipFolder(L"Program Files", L"Music", false) && !local::SkipFolder(L"ProgramData", L"D", false),
          "SkipFolder: the system and program folders are skipped at the root of a drive only");
    Check(local::SkipFolder(L"common", L"steamapps", false) && local::SkipFolder(L"Common", L"SteamApps", false) &&
              !local::SkipFolder(L"music", L"steamapps", false) && !local::SkipFolder(L"common", L"Music", false) &&
              !local::SkipFolder(L"Music", L"C:", true) && !local::SkipFolder(L"Users", L"C:", true) && !local::SkipFolder(L"", L"", false),
          "SkipFolder: the games of Steam are skipped, its soundtracks and the user's folders are not");
}

void TestTransportStream() {
    const auto bytes = [](const std::string& text) { return reinterpret_cast<const unsigned char*>(text.data()); };
    const std::string ts188 = TransportStream(1000, 188, 0), ts192 = TransportStream(1000, 192, 4), ts204 = TransportStream(1000, 204, 0);
    Check(local::LooksLikeTransportStream(bytes(ts188), ts188.size()), "Transport stream: 188-byte packets");
    Check(local::LooksLikeTransportStream(bytes(ts192), ts192.size()), "Transport stream: 192-byte packets (time code before the packet)");
    Check(local::LooksLikeTransportStream(bytes(ts204), ts204.size()), "Transport stream: 204-byte packets (error correction)");
    const std::string text = TypeScript(1000), zeros = Zeros(1000);
    Check(!local::LooksLikeTransportStream(bytes(text), text.size()) && !local::LooksLikeTransportStream(bytes(zeros), zeros.size()),
          "Transport stream: TypeScript and empty data are not one");
    std::string once = Zeros(1000);
    once[0] = 'G';
    Check(!local::LooksLikeTransportStream(bytes(once), once.size()), "Transport stream: one sync byte is not enough");
    std::string twice = once;
    twice[188] = 'G';
    Check(!local::LooksLikeTransportStream(bytes(twice), twice.size()), "Transport stream: two sync bytes are not enough");
    Check(!local::LooksLikeTransportStream(bytes(ts188), 376) && local::LooksLikeTransportStream(bytes(ts188), 377),
          "Transport stream: three packets are read, no byte beyond the data");
    Check(!local::LooksLikeTransportStream(nullptr, 0) && !local::LooksLikeTransportStream(nullptr, 1000), "Transport stream: no data");
    // A file that begins like a transport stream and one that does not.
    const fs::path folder = fs::temp_directory_path() / (L"maximus-local-ts-" + std::to_wstring(GetCurrentProcessId()));
    Check(Make(folder / L"video.ts", ts188) && Make(folder / L"code.ts", text) && Make(folder / L"empty.ts", ""), "Transport stream: test files written");
    Check(local::IsTransportStream(folder / L"video.ts") && !local::IsTransportStream(folder / L"code.ts") &&
              !local::IsTransportStream(folder / L"empty.ts") && !local::IsTransportStream(folder / L"missing.ts"),
          "Transport stream: a file is read from its first bytes");
    Remove(folder);
}

struct Tree {
    fs::path root;
    bool junction = false;
    std::vector<std::wstring> expected; // relative, in the search order of the ASCII names

    Tree() {
        root = fs::temp_directory_path() / (L"maximus-local-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L" \u00E9 \u2615");
        const fs::path music = root / L"Music", videos = root / L"Videos";
        const std::string song = Zeros(120 * kKiB), clip = Zeros(300 * kKiB);
        // Listed.
        for (const wchar_t* name : {L"Alpha.mp3", L"track 1.mp3", L"Track 2.flac", L"Track 10.flac", L"UPPER.MP3", L"\u65E5\u672C\u8A9E\u306E\u66F2.flac"})
            Make(music / name, song);
        Make(music / L"Album" / L"Dua Lipa \u2013 Don\u2019t Start Now \U0001F3B5.mp3", song);
        Make(music / L"Album" / L"Disc 2" / L"song.ogg", song);
        Make(music / L"M\u00F6tley Cr\u00FCe" / L"Kickstart My Heart.mp3", song);
        Make(music / L"Folder.mp3" / L"inside.mp3", song); // a folder named like a media file
        Make(root / L"steamapps" / L"music" / L"Soundtrack" / L"ost.mp3", song);
        Make(videos / L"Clip.mp4", clip);
        Make(videos / L"hd.m2ts", Zeros(200 * kKiB));
        Make(videos / L"movie.ts", TransportStream(2u << 20, 188, 0));
        Make(videos / L"night.mts", TransportStream(2u << 20, 192, 4));
        // Left out.
        Make(music / L"tiny.mp3", Zeros(10 * kKiB));
        Make(music / L"notes.txt", Zeros(200 * kKiB));
        Make(music / L"playlist.m3u", song);
        Make(music / L"noext", song);
        Make(music / L".mp3", song);
        Make(music / L"Secret.mp3", song);
        Hide(music / L"Secret.mp3");
        Make(music / L"HiddenDir" / L"h.mp3", song);
        Hide(music / L"HiddenDir");
        Make(root / L"node_modules" / L"pkg" / L"x.mp3", song);
        Make(root / L"AppData" / L"Local" / L"y.mp3", song);
        Make(root / L"$Recycle.Bin" / L"z.mp3", song);
        Make(root / L"steamapps" / L"common" / L"Game" / L"boss.mp3", song);
        Make(videos / L"small.mp4", Zeros(50 * kKiB));
        Make(videos / L"code.ts", TypeScript(2u << 20));
        Make(videos / L"tiny.ts", TransportStream(200 * kKiB, 188, 0));
        Make(videos / L"module.mts", TypeScript(2u << 20));
        junction = Junction(music / L"loop", root);
        expected = {L"Music\\Alpha.mp3",           L"Music\\track 1.mp3",          L"Music\\Track 2.flac",    L"Music\\Track 10.flac",
                    L"Music\\UPPER.MP3",           L"Music\\Album\\Disc 2\\song.ogg", L"Music\\Folder.mp3\\inside.mp3",
                    L"steamapps\\music\\Soundtrack\\ost.mp3", L"Videos\\Clip.mp4", L"Videos\\hd.m2ts", L"Videos\\movie.ts", L"Videos\\night.mts"};
    }

    ~Tree() {
        if (junction) RemoveDirectoryW((root / L"Music" / L"loop").c_str()); // the link itself, not what it leads to
        Remove(root);
    }
};

void TestScan(const Tree& tree) {
    const fs::path& root = tree.root;
    Check(tree.junction, "Scan: the junction of the test tree was created");
    const local::Result found = local::Scan(Search({root}));
    const std::vector<std::wstring> names = Relative(root, found.files);
    std::vector<std::wstring> ascii;
    for (const std::wstring& name : names)
        if (Ascii(name)) ascii.push_back(name);
    Expect(ascii == tree.expected, "Scan: the files listed, in the order of the search (ASCII names)", Joined(ascii));
    const std::set<std::wstring> distinct(names.begin(), names.end());
    Check(names.size() == tree.expected.size() + 3 && distinct.size() == names.size(), "Scan: three more files with names in other scripts, none twice");
    const std::set<std::wstring> unicode = {L"Music\\\u65E5\u672C\u8A9E\u306E\u66F2.flac", L"Music\\Album\\Dua Lipa \u2013 Don\u2019t Start Now \U0001F3B5.mp3",
                                            L"Music\\M\u00F6tley Cr\u00FCe\\Kickstart My Heart.mp3"};
    Check(std::all_of(unicode.begin(), unicode.end(), [&](const std::wstring& name) { return distinct.contains(name); }),
          "Scan: Japanese, accented, punctuation and emoji names come back exactly as written");
    Check(!found.truncated && !found.cancelled && found.folders >= 10, "Scan: complete");
    const auto index = [&](const wchar_t* name) {
        const auto at = std::find(names.begin(), names.end(), name);
        return at == names.end() ? -1 : static_cast<int>(at - names.begin());
    };
    // The files of a folder come before those of its subfolders.
    Check(index(L"Music\\UPPER.MP3") >= 0 && index(L"Music\\UPPER.MP3") < index(L"Music\\Album\\Disc 2\\song.ogg") &&
              index(L"Music\\\u65E5\u672C\u8A9E\u306E\u66F2.flac") < index(L"Music\\Album\\Disc 2\\song.ogg") &&
              index(L"Music\\Album\\Dua Lipa \u2013 Don\u2019t Start Now \U0001F3B5.mp3") < index(L"Music\\Album\\Disc 2\\song.ogg"),
          "Scan: the files of a folder come before those of its subfolders");

    // Roots that overlap: each folder is read once, in the turn of the root that names it.
    const fs::path music = root / L"Music", album = music / L"Album";
    const local::Result overlap = local::Scan(Search({album, music, music, fs::path(music.wstring() + L"\\"), album}));
    const std::vector<std::wstring> overlapped = Relative(root, overlap.files);
    const std::set<std::wstring> overlappedSet(overlapped.begin(), overlapped.end());
    Check(overlapped.size() == 10 && overlappedSet.size() == 10 && overlapped[0].starts_with(L"Music\\Album\\Dua Lipa") &&
              overlapped[1] == L"Music\\Album\\Disc 2\\song.ogg" && overlapped[2] == L"Music\\Alpha.mp3",
          "Scan: roots that overlap or repeat are each read once; the folder that is a root comes in its own turn");
    const local::Result roots = local::Scan(Search({root / L"Videos", music}));
    Check(roots.files.size() == 4 + 10 && Rel(root, roots.files.front()) == L"Videos\\Clip.mp4",
          "Scan: roots are searched in the order given");

    // Missing roots, a file as a root, no root.
    Check(local::Scan(Search({root / L"missing"})).files.empty() && local::Scan(Search({music / L"Alpha.mp3"})).files.empty() &&
              local::Scan(Search({})).files.empty() && local::Scan(Search({fs::path()})).files.empty(),
          "Scan: a missing folder, a file or no root gives an empty list");

    // Limits.
    local::Options three = Search({root});
    three.maxFiles = 3;
    const local::Result limited = local::Scan(three);
    Check(limited.files.size() == 3 && limited.truncated && !limited.cancelled, "Scan: maxFiles stops the search and says so");
    three.maxFiles = names.size();
    Check(local::Scan(three).files.size() == names.size() && !local::Scan(three).truncated, "Scan: as many files as the limit is not a truncation");
    three.maxFiles = names.size() - 1;
    Check(local::Scan(three).truncated, "Scan: one file over the limit is a truncation");
    local::Options lenient = Search({root});
    lenient.minBytes = 1;
    const local::Result everything = local::Scan(lenient);
    const auto has = [&](const wchar_t* name) {
        return std::any_of(everything.files.begin(), everything.files.end(), [&](const fs::path& file) { return Rel(root, file) == name; });
    };
    Check(has(L"Music\\tiny.mp3") && has(L"Videos\\small.mp4") && !has(L"Music\\notes.txt") && !has(L"Music\\Secret.mp3") && !has(L"Videos\\tiny.ts"),
          "Scan: minBytes changes the size limit only; hidden files, other extensions and small .ts stay out");
}

void TestProgress(const Tree& tree) {
    local::Options options = Search({tree.root});
    options.intervalMs = 0;
    std::vector<fs::path> received;
    size_t calls = 0, next = 0;
    bool contiguous = true;
    const local::Result result = local::Scan(options, nullptr, [&](const std::vector<fs::path>& files, size_t from) {
        ++calls;
        contiguous = contiguous && from == next && files.size() > from;
        next = files.size();
        received.insert(received.end(), files.begin() + static_cast<std::ptrdiff_t>(from), files.end());
    });
    Check(contiguous && received == result.files && calls >= 4, "Progress: every file is reported once, in order, folder after folder");

    // A long interval still gives the first files at once, then everything at the end.
    local::Options slow = Search({tree.root});
    slow.intervalMs = 3600u * 1000u * 24u;
    size_t slowCalls = 0, slowFirst = 0;
    std::vector<fs::path> slowReceived;
    const local::Result slowResult = local::Scan(slow, nullptr, [&](const std::vector<fs::path>& files, size_t from) {
        if (!slowCalls++) slowFirst = files.size();
        slowReceived.insert(slowReceived.end(), files.begin() + static_cast<std::ptrdiff_t>(from), files.end());
    });
    Check(slowCalls == 2 && slowFirst > 0 && slowFirst < slowResult.files.size() && slowReceived == slowResult.files,
          "Progress: with a long interval, the first files come at once and the rest at the end");

    // Cancelled before the search, and from the first call.
    std::atomic<bool> cancel{true};
    size_t none = 0;
    const local::Result before = local::Scan(options, &cancel, [&](const auto&, size_t) { ++none; });
    Check(before.cancelled && before.files.empty() && none == 0, "Cancel: set before the search, nothing is listed or reported");
    cancel = false;
    size_t reported = 0;
    const local::Result during = local::Scan(options, &cancel, [&](const std::vector<fs::path>& files, size_t) {
        reported = files.size();
        cancel = true;
    });
    Check(during.cancelled && !during.truncated && during.files.size() == reported && reported > 0 && reported < result.files.size(),
          "Cancel: from a progress call, the search ends with what was found so far");
}

void TestDeepTrees() {
    const fs::path root = fs::temp_directory_path() / (L"maximus-local-deep-" + std::to_wstring(GetCurrentProcessId()));
    const std::string song = Zeros(120 * kKiB);
    // Folders nested beyond kMaxDepth: the files down to that depth are listed.
    fs::path nest = root / L"Nest";
    std::vector<fs::path> levels;
    for (int level = 1; level <= local::kMaxDepth + 2; ++level) {
        nest /= L"a";
        levels.push_back(nest);
    }
    Make(root / L"Nest" / L"top.mp3", song);
    Make(levels[9] / L"ten.mp3", song);
    Make(levels[local::kMaxDepth - 1] / L"last.mp3", song);
    Make(levels[local::kMaxDepth] / L"too-deep.mp3", song);
    const local::Result nested = local::Scan(Search({root / L"Nest"}));
    const std::vector<std::wstring> nestedNames = Relative(root / L"Nest", nested.files);
    Check(nestedNames.size() == 3 && nestedNames[0] == L"top.mp3" && nestedNames[1].ends_with(L"ten.mp3") && nestedNames[2].ends_with(L"last.mp3"),
          "Deep: folders are read down to kMaxDepth, the files beyond are left out");

    // A path of 260 characters or more cannot be opened by Windows programs: left out, and the search goes on beside it.
    fs::path deep = root / L"Long";
    for (int level = 0; deep.wstring().size() < 300; ++level) deep /= std::wstring(24, wchar_t(L'a' + level % 26));
    Check(Make(Extended(deep) / L"unreachable.mp3", song) && Make(root / L"Long" / L"reachable.mp3", song) &&
              Make(Extended(root / L"Long" / L"b") / L"beside.mp3", song),
          "Deep: files in a folder of more than 260 characters written");
    const local::Result longer = local::Scan(Search({root / L"Long"}));
    const std::vector<std::wstring> longNames = Relative(root / L"Long", longer.files);
    Check(longNames == std::vector<std::wstring>{L"reachable.mp3", L"b\\beside.mp3"} && longer.folders > 10,
          "Deep: a file whose path has 260 characters or more is left out, the others are listed");
    Remove(root);
}

void TestPlaces(const Tree& tree) {
    const std::vector<local::Place> places = local::Places();
    Check(!places.empty() && places.front().kind == local::Place::Kind::Computer && !places.front().name.empty() && places.front().path.empty(),
          "Places: the entire computer comes first");
    bool order = true, named = true, folders = false, drives = false, onComputer = true;
    std::set<std::wstring> seen;
    bool distinct = true;
    local::Place::Kind last = local::Place::Kind::Computer;
    for (const auto& place : places) {
        order = order && place.kind >= last;
        last = place.kind;
        named = named && !place.name.empty();
        if (place.kind == local::Place::Kind::Computer) continue;
        std::wstring key = place.path.wstring();
        for (wchar_t& c : key) c = static_cast<wchar_t>(towlower(c));
        distinct = distinct && seen.insert(key).second;
        std::error_code ignored;
        if (place.kind == local::Place::Kind::Folder) {
            folders = true;
            onComputer = onComputer && fs::is_directory(place.path, ignored) && GetDriveTypeW(place.path.root_path().c_str()) != DRIVE_REMOTE;
        } else {
            drives = true;
            onComputer = onComputer && GetDriveTypeW(place.path.c_str()) == DRIVE_FIXED &&
                         place.name.starts_with(place.path.wstring().substr(0, 2) + L" \u2014 ");
        }
    }
    Check(order && named && distinct && onComputer, "Places: the computer, then the folders, then the drives; named, distinct, on this computer");
    Check(drives, "Places: the fixed drives are listed");
    std::fprintf(stdout, "  places: %zu (folders of the user: %s)\n", places.size(), folders ? "yes" : "none");
    wchar_t system[8]{};
    GetEnvironmentVariableW(L"SystemDrive", system, 8);
    Check(std::any_of(places.begin(), places.end(), [&](const local::Place& place) {
              return place.kind == local::Place::Kind::Drive && _wcsnicmp(place.path.c_str(), system, 2) == 0;
          }),
          "Places: the system drive is listed");

    const std::vector<fs::path> everywhere = local::Roots(places, 0);
    std::vector<fs::path> wanted;
    for (const auto& place : places)
        if (place.kind == local::Place::Kind::Folder) wanted.push_back(place.path);
    for (const auto& place : places)
        if (place.kind == local::Place::Kind::Drive) wanted.push_back(place.path);
    Check(everywhere == wanted && !everywhere.empty(), "Roots: the entire computer is the user's folders, then every drive");
    bool single = true;
    for (size_t i = 1; i < places.size(); ++i) single = single && local::Roots(places, i) == std::vector<fs::path>{places[i].path};
    Check(single && local::Roots(places, places.size()).empty() && local::Roots({}, 0).empty(), "Roots: any other place is its own folder; a wrong choice has none");

    // Tests give their own places; the real ones come back with an empty list.
    local::SetPlacesForTest({{local::Place::Kind::Computer, L"All", {}},
                             {local::Place::Kind::Folder, L"Music", tree.root / L"Music"},
                             {local::Place::Kind::Folder, L"Videos", tree.root / L"Videos"}});
    const std::vector<local::Place> injected = local::Places();
    const std::vector<fs::path> injectedRoots = local::Roots(injected, 0);
    Check(injected.size() == 3 && injected[1].name == L"Music" && injectedRoots == std::vector<fs::path>{tree.root / L"Music", tree.root / L"Videos"},
          "Places: a prepared tree replaces the real places");
    local::SetPlacesForTest({});
    Check(local::Places().size() == places.size(), "Places: the real places come back");
}

bool Under(const std::wstring& path, const std::wstring& root) {
    return path.size() > root.size() && _wcsnicmp(path.c_str(), root.c_str(), root.size()) == 0 && path[root.size()] == L'\\';
}

std::wstring Trimmed(const fs::path& path) {
    std::wstring text = path.wstring();
    while (text.size() > 1 && text.back() == L'\\') text.pop_back();
    return text;
}

// The folders and drives of this computer, as the Player searches them: the search ends, and what it lists is sound.
void TestThisComputer() {
    const std::vector<local::Place> places = local::Places();
    const std::vector<fs::path> roots = local::Roots(places, 0);
    std::vector<std::wstring> bases;
    for (const fs::path& root : roots) bases.push_back(Trimmed(root));
    local::Options options = Search(roots);
    options.maxFiles = 3000;
    std::atomic<bool> cancel{false}, finished{false};
    std::thread watchdog([&] {
        for (int i = 0; i < 100 && !finished; ++i) Sleep(100);
        cancel = true;
    });
    const ULONGLONG started = GetTickCount64();
    ULONGLONG firstAt = 0;
    const local::Result result = local::Scan(options, &cancel, [&](const std::vector<fs::path>&, size_t) {
        if (!firstAt) firstAt = GetTickCount64() - started;
    });
    finished = true;
    watchdog.join();
    const ULONGLONG elapsed = GetTickCount64() - started;
    std::fprintf(stdout, "  this computer: %zu files, %zu folders in %llu ms (%s%s), first files after %llu ms\n", result.files.size(), result.folders,
                 elapsed, result.cancelled ? "stopped after 10 s" : "complete", result.truncated ? ", limit reached" : "", firstAt);
    for (size_t i = 0; i < result.files.size() && i < 5; ++i)
        std::fprintf(stdout, "    e.g. %s\n", net::WideToUtf8(result.files[i * result.files.size() / std::min<size_t>(5, result.files.size())].wstring()).c_str());
    std::set<std::wstring> seen;
    size_t missing = 0, notMedia = 0, twice = 0, excluded = 0, tooLong = 0;
    std::wstring example;
    for (const fs::path& file : result.files) {
        const std::wstring text = file.wstring();
        std::error_code ignored;
        if (!fs::exists(file, ignored)) ++missing;
        if (!formats::IsMediaFile(file)) ++notMedia;
        if (text.size() >= MAX_PATH) ++tooLong;
        std::wstring key = text;
        for (wchar_t& c : key) c = static_cast<wchar_t>(towlower(c));
        if (!seen.insert(key).second) ++twice;
        // The file is below one of the roots, and no folder between them is one that is skipped.
        const std::wstring* base = nullptr;
        for (const std::wstring& root : bases)
            if (Under(text, root) && (!base || root.size() > base->size())) base = &root;
        if (!base) {
            ++excluded;
            example = text;
            continue;
        }
        std::wstring parent = base->substr(base->rfind(L'\\') + 1);
        bool driveRoot = base->size() == 2 && (*base)[1] == L':';
        for (const auto& part : fs::path(text.substr(base->size() + 1)).parent_path()) {
            if (local::SkipFolder(part.wstring(), parent, driveRoot)) {
                ++excluded;
                example = text;
            }
            parent = part.wstring();
            driveRoot = false;
        }
    }
    Check(result.files.size() <= options.maxFiles && result.folders > 0, "This computer: the search ends within its limits");
    Expect(missing == 0, "This computer: every file listed exists", std::to_wstring(missing));
    Expect(notMedia == 0, "This computer: every file listed is a media file", std::to_wstring(notMedia));
    Expect(twice == 0, "This computer: no file is listed twice", std::to_wstring(twice));
    Expect(tooLong == 0, "This computer: no path of 260 characters or more", std::to_wstring(tooLong));
    Expect(excluded == 0, "This computer: nothing from a folder that is skipped", example);
}

} // namespace

int wmain() {
    TestRules();
    TestTransportStream();
    {
        const Tree tree;
        TestScan(tree);
        TestProgress(tree);
        TestPlaces(tree);
    }
    TestDeepTrees();
    TestThisComputer();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("[OK Local] file rules, skipped folders, order, links, deep paths, Unicode names, progress, cancellation, places and a real search verified");
    return 0;
}
