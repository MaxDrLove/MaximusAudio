// Network media sources of the Player's browser: UPnP/DLNA media servers (found by an SSDP search and browsed or
// searched with ContentDirectory SOAP calls, whose HTTP and XML helpers live in Casting.h) and Windows network
// locations (mapped drives, computers of the Network folder, shared folders over SMB). Discover, Browse and Search
// block, so the Player calls them from worker threads and passes a cancel flag that they poll between steps. The
// parsers (ParseServer, ParseDidl, ParseDuration, SearchCriteria, NormalizeShare) are pure functions.
#include "NetworkMedia.h"

#include "Casting.h"
#include "MediaFormats.h"
#include "MediaLinks.h"
#include "StudioCore.h"

#include <lm.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <winnetwk.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <deque>
#include <set>

namespace maximus_studio::netmedia {
namespace {

using Microsoft::WRL::ComPtr;

constexpr auto npos = std::wstring_view::npos;
// How long (milliseconds) the SSDP search waits for media servers to answer.
constexpr int kSsdpMs = 3000;
// Paging of Browse and Search: objects asked per call, and the largest SOAP answer accepted (16 MB).
constexpr size_t kPageSize = 200;
constexpr size_t kPageBytes = 16u << 20;
// A search text is cut to this many words.
constexpr size_t kMaxWords = 6;
// Limits of the folder-by-folder search used when a server cannot search: containers visited, objects examined in
// total, objects read per container, and nesting depth. They stop a huge library from keeping the crawl busy.
constexpr size_t kCrawlContainers = 400;
constexpr size_t kCrawlObjects = 20000;
constexpr size_t kCrawlLevel = 2000;
constexpr int kCrawlDepth = 5;
// The same kind of limits for searching Windows folders: nesting depth and directory entries visited.
constexpr int kFolderDepth = 8;
constexpr size_t kFolderVisits = 50000;

// Test hook installed by SetDiscovery.
std::atomic<Discovery> g_discovery{nullptr};

std::wstring Trim(std::wstring_view text) {
    while (!text.empty() && iswspace(text.front())) text.remove_prefix(1);
    while (!text.empty() && iswspace(text.back())) text.remove_suffix(1);
    return std::wstring(text);
}

// Lower-cased copy for case-insensitive matching (CharLowerBuffW handles non-ASCII letters too).
std::wstring Folded(std::wstring_view text) {
    std::wstring out(text);
    if (!out.empty()) CharLowerBuffW(out.data(), static_cast<DWORD>(out.size()));
    return out;
}

// Splits a search text at blanks into at most kMaxWords words, optionally lower-cased.
std::vector<std::wstring> Words(std::wstring_view text, bool fold) {
    std::vector<std::wstring> words;
    for (size_t at = 0; at < text.size() && words.size() < kMaxWords;) {
        while (at < text.size() && iswspace(text[at])) ++at;
        const size_t start = at;
        while (at < text.size() && !iswspace(text[at])) ++at;
        if (at > start) words.push_back(fold ? Folded(text.substr(start, at - start)) : std::wstring(text.substr(start, at - start)));
    }
    return words;
}

// True when every word occurs in the text (both already lower-cased).
bool HasAll(const std::vector<std::wstring>& folded, const std::wstring& text) {
    return std::all_of(folded.begin(), folded.end(), [&](const std::wstring& word) { return text.find(word) != std::wstring::npos; });
}

// Leading decimal digits of a server answer as a number; it stops at the first other character or once the value
// is already above 100 million, so a hostile answer cannot overflow it.
size_t ToSize(std::wstring_view text) {
    size_t value = 0;
    for (const wchar_t c : text) {
        if (c < L'0' || c > L'9' || value > 100000000) break;
        value = value * 10 + static_cast<size_t>(c - L'0');
    }
    return value;
}

// "http-get:*:audio/mpeg:DLNA.ORG_PN=MP3": protocol, network, content format, additional information.
// An empty value is accepted (the server gave no details); otherwise only http-get resources of audio, video or
// generic stream types count, because the Player downloads them over HTTP.
bool Playable(std::wstring_view protocolInfo) {
    if (protocolInfo.empty()) return true;
    const size_t first = protocolInfo.find(L':');
    const size_t second = first == npos ? npos : protocolInfo.find(L':', first + 1);
    const size_t third = second == npos ? npos : protocolInfo.find(L':', second + 1);
    if (third == npos || Folded(protocolInfo.substr(0, first)) != L"http-get") return false;
    const std::wstring format = Folded(protocolInfo.substr(second + 1, third - second - 1));
    return format == L"*" || format.rfind(L"audio/", 0) == 0 || format.rfind(L"video/", 0) == 0 ||
           format == L"application/ogg" || format == L"application/x-ogg" || format == L"application/octet-stream" ||
           format == L"application/vnd.apple.mpegurl" || format == L"application/x-mpegurl";
}

// UNC root of a computer: two leading backslashes and a name, with no share after it.
bool IsComputerPath(std::wstring_view path) { return path.size() > 2 && path.substr(0, 2) == L"\\\\" && path.find(L'\\', 2) == npos; }

// Appends a name to a folder path, adding the separator only when it is missing.
std::wstring Join(std::wstring_view folder, std::wstring_view name) {
    std::wstring path(folder);
    if (!path.empty() && path.back() != L'\\') path += L'\\';
    return path + std::wstring(name);
}

// File name without its extension; a leading dot belongs to the name, not to an extension.
std::wstring Stem(std::wstring_view name) {
    const size_t dot = name.rfind(L'.');
    return std::wstring(dot == npos || dot == 0 ? name : name.substr(0, dot));
}

// Natural order like File Explorer: digits compare as numbers, so track 2 comes before track 10.
bool NaturalLess(const std::wstring& a, const std::wstring& b) { return StrCmpLogicalW(a.c_str(), b.c_str()) < 0; }

// Folders first, then natural order by title.
void SortByTitle(std::vector<Entry>& entries) {
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        return a.folder != b.folder ? a.folder : NaturalLess(a.title, b.title);
    });
}

// ---- UPnP / DLNA media servers: ContentDirectory Browse and Search over SOAP ------------------------------------------
// UPnP.

// One answer of Browse or Search: the entries parsed from it, how many objects the server says it returned, and the
// total number of matches it reports (0 when it does not say).
struct Page {
    std::vector<Entry> entries;
    size_t returned = 0, total = 0;
};

// One Browse (direct children of a container) or Search SOAP call that starts at index start and asks for kPageSize
// objects. The answer carries the DIDL-Lite document in its Result element, normally XML-escaped.
HRESULT ReadPage(const Server& server, bool search, std::wstring_view container, std::wstring_view criteria, size_t start,
                 Page& page, std::wstring& message) {
    std::vector<std::pair<std::wstring, std::wstring>> arguments;
    if (search) arguments = {{L"ContainerID", std::wstring(container)}, {L"SearchCriteria", std::wstring(criteria)}};
    else arguments = {{L"ObjectID", std::wstring(container)}, {L"BrowseFlag", L"BrowseDirectChildren"}};
    arguments.insert(arguments.end(), {{L"Filter", L"*"},
                                       {L"StartingIndex", std::to_wstring(start)},
                                       {L"RequestedCount", std::to_wstring(kPageSize)},
                                       {L"SortCriteria", L""}});
    std::wstring response;
    if (const HRESULT hr = cast::SoapCall(server.control, server.service, search ? L"Search" : L"Browse", arguments, kPageBytes,
                                          response, message);
        FAILED(hr))
        return hr;
    // Some servers send the DIDL-Lite document as raw XML instead of an escaped (or CDATA) Result.
    cast::XmlElement raw;
    page.entries = ParseDidl(cast::NextXmlElement(response, 0, {L"DIDL-Lite"}, raw) ? std::wstring_view(response)
                                                                                      : std::wstring_view(cast::XmlText(response, L"Result")));
    page.returned = ToSize(cast::XmlText(response, L"NumberReturned"));
    page.total = ToSize(cast::XmlText(response, L"TotalMatches"));
    if (!page.returned) page.returned = page.entries.size();
    return S_OK;
}

// Reads consecutive pages until limit entries are collected (the listing is then marked truncated if more exist), the
// server has no more, a call fails or the operation is cancelled. Without a reported total, a page shorter than
// kPageSize means the end.
Listing Pages(const Server& server, bool search, std::wstring_view container, std::wstring_view criteria, size_t limit,
              const std::atomic<bool>& cancel) {
    Listing listing;
    for (size_t start = 0; !cancel.load();) {
        Page page;
        if (const HRESULT hr = ReadPage(server, search, container, criteria, start, page, listing.message); FAILED(hr)) {
            // A failure after the first pages keeps what was read.
            if (listing.entries.empty()) listing.error = hr;
            else listing.truncated = true;
            break;
        }
        for (Entry& entry : page.entries) listing.entries.push_back(std::move(entry));
        start += page.returned;
        const bool more = page.total ? start < page.total : page.returned >= kPageSize;
        if (listing.entries.size() >= limit) {
            listing.truncated = more || listing.entries.size() > limit;
            listing.entries.resize(std::min(listing.entries.size(), limit));
            break;
        }
        if (!page.returned || !more) break;
    }
    return listing;
}

bool Matches(const std::vector<std::wstring>& words, const Entry& entry) {
    return HasAll(words, Folded(entry.title + L" " + entry.artist + L" " + entry.album));
}

// Search through the folders, for servers that cannot search or do not understand the criteria.
// Breadth-first from the start container, bounded by the kCrawl limits; reaching one marks the result truncated.
Listing Crawl(const Server& server, std::wstring_view start, std::wstring_view text, const std::atomic<bool>& cancel) {
    Listing result;
    const std::vector<std::wstring> words = Words(text, true);
    std::deque<std::pair<std::wstring, int>> pending{{std::wstring(start), 0}};
    std::set<std::wstring> folders{std::wstring(start)}, seen;
    size_t objects = 0, visited = 0;
    while (!pending.empty() && !cancel.load()) {
        const auto [container, depth] = pending.front();
        pending.pop_front();
        if (++visited > kCrawlContainers) {
            result.truncated = true;
            break;
        }
        Listing level = Pages(server, false, container, {}, kCrawlLevel, cancel);
        if (FAILED(level.error)) {
            if (visited == 1) {
                result.error = level.error;
                result.message = level.message;
            }
            continue;
        }
        result.truncated |= level.truncated;
        for (Entry& entry : level.entries) {
            if (++objects > kCrawlObjects) {
                result.truncated = true;
                return result;
            }
            if (entry.folder) {
                if (depth + 1 < kCrawlDepth && folders.insert(entry.node).second) pending.emplace_back(entry.node, depth + 1);
                continue;
            }
            if (!Matches(words, entry) || !seen.insert(entry.url).second) continue;
            result.entries.push_back(std::move(entry));
            if (result.entries.size() >= kMaxMatches) {
                result.truncated = true;
                return result;
            }
        }
    }
    return result;
}

// Asks the server to search when its GetSearchCapabilities allow the words; if it cannot, or the call fails, the
// folders are crawled instead. Folders in a server answer are dropped: only media are matches.
Listing SearchUpnp(const Server& server, std::wstring_view node, std::wstring_view text, const std::atomic<bool>& cancel) {
    std::wstring response, ignored;
    std::wstring capabilities;
    if (SUCCEEDED(cast::SoapCall(server.control, server.service, L"GetSearchCapabilities", {}, 64 * 1024, response, ignored)))
        capabilities = cast::XmlText(response, L"SearchCaps");
    if (const std::wstring criteria = SearchCriteria(capabilities, text); !criteria.empty()) {
        Listing listing = Pages(server, true, node, criteria, kMaxMatches, cancel);
        if (SUCCEEDED(listing.error)) {
            std::erase_if(listing.entries, [](const Entry& entry) { return entry.folder; });
            return listing;
        }
    }
    return Crawl(server, node, text, cancel);
}

// SSDP search for media servers, then a description document is read from each answer. Devices without a
// ContentDirectory service are skipped, duplicates (same UDN, else same control URL) are merged, and the result is
// sorted by name.
std::vector<Server> DiscoverUpnp(std::wstring& error) {
    std::vector<Server> servers;
    for (const auto& [location, xml] : cast::ReadDescriptions(cast::Search(cast::kMediaServer, kSsdpMs, error))) {
        Server server;
        if (!ParseServer(xml, location, server)) continue;
        const bool known = std::any_of(servers.begin(), servers.end(), [&](const Server& other) {
            return !server.id.empty() ? other.id == server.id : other.control == server.control;
        });
        if (!known) servers.push_back(std::move(server));
    }
    std::sort(servers.begin(), servers.end(), [](const Server& a, const Server& b) { return Folded(a.name) < Folded(b.name); });
    return servers;
}

// ---- Windows network locations: mapped drives, computers of the Network folder, SMB shares and folders -------------
// Windows.

// Initializes COM on the calling worker thread for the shell calls below and balances it on exit.
struct ComScope {
    HRESULT result;
    ComScope() : result(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
    ~ComScope() {
        if (SUCCEEDED(result)) CoUninitialize();
    }
    // RPC_E_CHANGED_MODE: the thread already has another apartment, which is usable.
    bool Usable() const { return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE; }
};

// Drive letters that map to network shares (DRIVE_REMOTE), labelled with their remote path. The error mode keeps
// Windows from showing a system error box when an unreachable drive is queried.
std::vector<Server> MappedDrives() {
    std::vector<Server> drives;
    const UINT previous = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    wchar_t buffer[512]{};
    const DWORD length = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(buffer) - 1), buffer);
    for (const wchar_t* root = buffer; length && length < std::size(buffer) && *root; root += wcslen(root) + 1) {
        if (GetDriveTypeW(root) != DRIVE_REMOTE) continue;
        const std::wstring letter(root, 2);
        wchar_t remote[MAX_PATH]{};
        DWORD size = static_cast<DWORD>(std::size(remote));
        Server drive;
        drive.kind = Kind::Windows;
        drive.mapped = true;
        drive.id = root;
        drive.name = WNetGetConnectionW(letter.c_str(), remote, &size) == NO_ERROR && *remote ? letter + L" (" + remote + L")" : letter;
        drives.push_back(std::move(drive));
    }
    SetErrorMode(previous);
    return drives;
}

// Computers listed by the Network folder of the shell (needs network discovery to be on).
// This computer and entries that are not plain computer paths are left out; the result is in natural order.
std::vector<Server> NetworkComputers(std::wstring& error) {
    std::vector<Server> computers;
    const ComScope com;
    if (!com.Usable()) {
        error = L"COM";
        return computers;
    }
    PIDLIST_ABSOLUTE network = nullptr;
    ComPtr<IShellFolder> folder;
    ComPtr<IEnumIDList> items;
    if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_NetworkFolder, 0, nullptr, &network)) &&
        SUCCEEDED(SHBindToObject(nullptr, network, nullptr, IID_PPV_ARGS(&folder))) &&
        SUCCEEDED(folder->EnumObjects(nullptr, SHCONTF_FOLDERS, &items)) && items) {
        wchar_t self[MAX_COMPUTERNAME_LENGTH + 1]{};
        DWORD selfSize = static_cast<DWORD>(std::size(self));
        GetComputerNameW(self, &selfSize);
        PITEMID_CHILD child = nullptr;
        while (items->Next(1, &child, nullptr) == S_OK) {
            STRRET parsing{};
            wchar_t path[MAX_PATH]{};
            if (SUCCEEDED(folder->GetDisplayNameOf(child, SHGDN_FORPARSING, &parsing)) &&
                SUCCEEDED(StrRetToBufW(&parsing, child, path, static_cast<UINT>(std::size(path)))) && IsComputerPath(path) &&
                path[2] != L'?' && path[2] != L'.' && _wcsicmp(path + 2, self) != 0) {
                Server computer;
                computer.kind = Kind::Windows;
                computer.id = path;
                computer.name = path + 2;
                computers.push_back(std::move(computer));
            }
            CoTaskMemFree(child);
            child = nullptr;
        }
    }
    CoTaskMemFree(network);
    std::sort(computers.begin(), computers.end(), [](const Server& a, const Server& b) { return NaturalLess(a.name, b.name); });
    return computers;
}

std::vector<Server> DiscoverWindows(std::wstring& error) {
    std::vector<Server> servers = MappedDrives();
    for (Server& computer : NetworkComputers(error)) servers.push_back(std::move(computer));
    return servers;
}

// Calls visit(data) for each entry of a folder except "." and ".."; visit returns false to stop. Returns the Windows error.
template <typename Visit>
DWORD Enumerate(const std::wstring& folder, Visit&& visit) {
    WIN32_FIND_DATAW data{};
    // Basic information (no short names) and large fetch buffers make listing a big or remote folder faster.
    // ERROR_FILE_NOT_FOUND only means that nothing matched, that is an empty folder.
    const HANDLE find = FindFirstFileExW(Join(folder, L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                         FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : error;
    }
    do {
        const std::wstring_view name = data.cFileName;
        if (name != L"." && name != L".." && !visit(data)) break;
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return ERROR_SUCCESS;
}

// Entries that are never shown: hidden and system items and the housekeeping folders of NAS devices.
bool Skipped(const WIN32_FIND_DATAW& data) {
    if (data.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) return true;
    const std::wstring_view name = data.cFileName;
    return name == L"@eaDir" || name == L"#recycle"; // NAS housekeeping folders
}

bool IsFolder(const WIN32_FIND_DATAW& data) { return (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0; }

// Disk shares of a computer from NetShareEnum (information level 1: name and type). Administrative and special
// shares, and anything that is not a disk, are left out. ERROR_MORE_DATA still returns usable entries.
Listing Shares(const std::wstring& computer) {
    Listing listing;
    SHARE_INFO_1* info = nullptr;
    DWORD read = 0, total = 0;
    std::wstring name = computer;
    const NET_API_STATUS status =
        NetShareEnum(name.data(), 1, reinterpret_cast<LPBYTE*>(&info), MAX_PREFERRED_LENGTH, &read, &total, nullptr);
    if (status != NERR_Success && status != ERROR_MORE_DATA) {
        listing.error = HRESULT_FROM_WIN32(status);
        return listing;
    }
    for (DWORD i = 0; i < read; ++i) {
        const std::wstring share = info[i].shi1_netname;
        const DWORD type = info[i].shi1_type;
        if ((type & STYPE_MASK) != STYPE_DISKTREE || (type & STYPE_SPECIAL) || share.empty() || share.back() == L'$') continue;
        Entry entry;
        entry.folder = true;
        entry.node = Join(computer, share);
        entry.title = share;
        listing.entries.push_back(std::move(entry));
    }
    if (info) NetApiBufferFree(info);
    SortByTitle(listing.entries);
    return listing;
}

// One folder level: its subfolders and the files whose extension is a supported media format. Stops at kMaxEntries
// (the listing is then truncated) or when cancelled.
Listing BrowseFolder(const std::wstring& folder, const std::atomic<bool>& cancel) {
    Listing listing;
    const DWORD error = Enumerate(folder, [&](const WIN32_FIND_DATAW& data) {
        if (cancel.load()) return false;
        if (Skipped(data)) return true;
        const bool directory = IsFolder(data);
        if (!directory && !formats::IsMediaFile(data.cFileName)) return true;
        if (listing.entries.size() >= kMaxEntries) {
            listing.truncated = true;
            return false;
        }
        Entry entry;
        entry.folder = directory;
        if (directory) {
            entry.title = data.cFileName;
            entry.node = Join(folder, data.cFileName);
        } else {
            entry.title = Stem(data.cFileName);
            entry.url = Join(folder, data.cFileName);
        }
        listing.entries.push_back(std::move(entry));
        return true;
    });
    if (error != ERROR_SUCCESS) listing.error = HRESULT_FROM_WIN32(error);
    SortByTitle(listing.entries);
    return listing;
}

// Depth-first search below a folder for media files whose path (relative to where the search started) contains every
// word. It is bounded by kFolderDepth, kFolderVisits and kMaxMatches, and stops as soon as the operation is cancelled.
class FolderSearch {
public:
    FolderSearch(std::vector<std::wstring> words, const std::atomic<bool>& cancel, Listing& out)
        : words_(std::move(words)), cancel_(cancel), out_(out) {}

    // `relative`: path below the folder where the search started, what the words are looked for in.
    void Run(const std::wstring& folder, const std::wstring& relative, int depth) {
        std::vector<std::wstring> subfolders;
        const std::wstring_view place = std::wstring_view(folder).substr(folder.find_last_of(L'\\') + 1);
        const DWORD error = Enumerate(folder, [&](const WIN32_FIND_DATAW& data) {
            if (Stopped()) return false;
            if (Skipped(data)) return true;
            if (++visits_ > kFolderVisits) {
                out_.truncated = true;
                return false;
            }
            const std::wstring name = data.cFileName;
            if (IsFolder(data)) {
                // Links to folders are listed but not followed: they can loop.
                if (depth + 1 < kFolderDepth && !(data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) subfolders.push_back(name);
                return true;
            }
            if (!formats::IsMediaFile(name) || !HasAll(words_, Folded(relative.empty() ? name : relative + L"\\" + name))) return true;
            Entry entry;
            entry.title = Stem(name);
            entry.url = Join(folder, name);
            entry.place = place;
            out_.entries.push_back(std::move(entry));
            if (out_.entries.size() >= kMaxMatches) {
                out_.truncated = true;
                return false;
            }
            return true;
        });
        if (error != ERROR_SUCCESS && depth == 0) out_.error = HRESULT_FROM_WIN32(error);
        for (const std::wstring& name : subfolders) {
            if (Stopped()) return;
            Run(Join(folder, name), relative.empty() ? name : relative + L"\\" + name, depth + 1);
        }
    }

private:
    bool Stopped() const { return cancel_.load() || out_.truncated; }

    std::vector<std::wstring> words_;
    const std::atomic<bool>& cancel_;
    Listing& out_;
    size_t visits_ = 0;
};

// A computer path is searched share by share, a folder directly. Matches are sorted by path in natural order.
Listing SearchWindows(const std::wstring& node, std::wstring_view text, const std::atomic<bool>& cancel) {
    Listing result;
    FolderSearch search(Words(text, true), cancel, result);
    if (IsComputerPath(node)) {
        const Listing shares = Shares(node);
        result.error = shares.error;
        for (const Entry& share : shares.entries) search.Run(share.node, {}, 0);
    } else {
        search.Run(node, {}, 0);
    }
    std::stable_sort(result.entries.begin(), result.entries.end(), [](const Entry& a, const Entry& b) { return NaturalLess(a.url, b.url); });
    return result;
}

} // namespace

// Reads friendlyName, UDN and the ContentDirectory service of a UPnP device description. Control URLs are usually
// relative, so they are resolved against URLBase or, when that is missing, the address the description came from.
bool ParseServer(std::wstring_view xml, std::wstring_view location, Server& server) {
    server = Server{};
    server.location = location;
    server.name = cast::XmlText(xml, L"friendlyName");
    server.id = cast::XmlText(xml, L"UDN");
    std::wstring base = cast::XmlText(xml, L"URLBase");
    if (base.empty()) base = location;
    cast::XmlElement service;
    for (size_t from = 0; cast::NextXmlElement(xml, from, {L"service"}, service); from = service.end) {
        const std::wstring type = cast::XmlText(service.body, L"serviceType");
        if (type.find(L":service:ContentDirectory:") == std::wstring::npos) continue;
        const std::wstring control = cast::XmlText(service.body, L"controlURL");
        if (control.empty()) continue;
        server.control = media::ResolveLink(base, control);
        server.service = type;
        break;
    }
    if (server.name.empty()) server.name = media::LinkHost(location);
    return media::IsWebLink(server.control);
}

// Accepts one to three colon-separated fields (S, M:S or H:M:S, the last with an optional fraction). Each field is
// added to the running total after multiplying it by 60, so 1:02:03.5 gives 3723.5 seconds.
double ParseDuration(std::wstring_view text) {
    const std::wstring value = Trim(text);
    double total = 0.0;
    size_t at = 0;
    for (int fields = 0;; ++fields) {
        if (fields == 3) return 0.0;
        const size_t start = at;
        double number = 0.0;
        while (at < value.size() && value[at] >= L'0' && value[at] <= L'9') number = number * 10 + (value[at++] - L'0');
        if (at == start) return 0.0;
        if (at < value.size() && value[at] == L'.') {
            double scale = 0.1;
            for (++at; at < value.size() && value[at] >= L'0' && value[at] <= L'9'; ++at, scale /= 10) number += (value[at] - L'0') * scale;
        }
        total = total * 60.0 + number;
        if (at == value.size()) return total;
        if (value[at] != L':') return 0.0;
        ++at;
    }
}

// DIDL-Lite: every container element becomes a folder, every item element a media entry. Items that are not audio or
// video, or that have no playable res element, are dropped. Spaces in a resource URL are escaped because some servers
// send them raw; the artist falls back to the creator property.
std::vector<Entry> ParseDidl(std::wstring_view didl) {
    std::vector<Entry> entries;
    cast::XmlElement object;
    for (size_t from = 0; cast::NextXmlElement(didl, from, {L"container", L"item"}, object); from = object.end) {
        const std::wstring id = cast::XmlAttribute(object.tag, L"id");
        if (id.empty()) continue;
        Entry entry;
        entry.title = cast::XmlText(object.body, L"title");
        if (object.name == L"container") {
            entry.folder = true;
            entry.node = id;
            if (entry.title.empty()) entry.title = id;
            entries.push_back(std::move(entry));
            continue;
        }
        const std::wstring type = cast::XmlText(object.body, L"class");
        if (!type.empty() && type.rfind(L"object.item.audioItem", 0) != 0 && type.rfind(L"object.item.videoItem", 0) != 0) continue;
        cast::XmlElement resource;
        for (size_t at = 0; cast::NextXmlElement(object.body, at, {L"res"}, resource); at = resource.end) {
            if (!Playable(cast::XmlAttribute(resource.tag, L"protocolInfo"))) continue;
            std::wstring url = Trim(cast::XmlUnescape(resource.body));
            for (size_t space = url.find(L' '); space != std::wstring::npos; space = url.find(L' ', space + 3)) url.replace(space, 1, L"%20");
            if (!media::IsWebLink(url)) continue;
            entry.url = std::move(url);
            entry.duration = ParseDuration(cast::XmlAttribute(resource.tag, L"duration"));
            break;
        }
        if (entry.url.empty()) continue;
        if (entry.title.empty()) entry.title = media::LinkTitle(entry.url);
        entry.artist = cast::XmlText(object.body, L"artist");
        if (entry.artist.empty()) entry.artist = cast::XmlText(object.body, L"creator");
        entry.album = cast::XmlText(object.body, L"album");
        entries.push_back(std::move(entry));
    }
    return entries;
}

// Builds the SearchCriteria expression: every word must match at least one of the properties the server can search
// (title, artist, album), joined with and/or and with quotes and backslashes inside a word escaped. When upnp:class
// is searchable the result is restricted to audio and video items.
std::wstring SearchCriteria(std::wstring_view capabilities, std::wstring_view text) {
    bool all = false;
    std::set<std::wstring> supported;
    for (size_t start = 0; start <= capabilities.size();) {
        const size_t comma = std::min(capabilities.find(L',', start), capabilities.size());
        const std::wstring name = Trim(capabilities.substr(start, comma - start));
        if (name == L"*") all = true;
        else if (!name.empty()) supported.insert(name);
        start = comma + 1;
    }
    const auto has = [&](const wchar_t* property) { return all || supported.count(property) != 0; };
    std::vector<const wchar_t*> fields;
    for (const wchar_t* property : {L"dc:title", L"upnp:artist", L"upnp:album"})
        if (has(property)) fields.push_back(property);
    const std::vector<std::wstring> words = Words(text, false);
    if (fields.empty() || words.empty()) return {};
    std::wstring criteria;
    for (const std::wstring& word : words) {
        std::wstring quoted = L"\"";
        for (const wchar_t c : word) {
            if (c == L'"' || c == L'\\') quoted += L'\\';
            quoted += c;
        }
        quoted += L'"';
        if (!criteria.empty()) criteria += L" and ";
        criteria += L'(';
        for (size_t i = 0; i < fields.size(); ++i) criteria += (i ? L" or " : L"") + std::wstring(fields[i]) + L" contains " + quoted;
        criteria += L')';
    }
    if (has(L"upnp:class"))
        criteria += L" and (upnp:class derivedfrom \"object.item.audioItem\" or upnp:class derivedfrom \"object.item.videoItem\")";
    return criteria;
}

// Accepts smb:// and file:// links and forward slashes and turns them into a UNC path. Empty results mean an invalid
// place: no host, a device path (question mark or dot after the slashes), characters not allowed in Windows names, or
// doubled separators.
std::wstring NormalizeShare(std::wstring_view text) {
    std::wstring path = Trim(text);
    for (const std::wstring_view scheme : {std::wstring_view(L"smb://"), std::wstring_view(L"file://")}) {
        if (path.size() > scheme.size() && Folded(path.substr(0, scheme.size())) == scheme) {
            path = L"\\\\" + path.substr(scheme.size());
            break;
        }
    }
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (path.size() > 2 && path.back() == L'\\') path.pop_back();
    if (path.size() < 3 || path.substr(0, 2) != L"\\\\") return {};
    const std::wstring_view rest = std::wstring_view(path).substr(2);
    if (rest[0] == L'\\' || rest[0] == L'?' || rest[0] == L'.' || rest.find_first_of(L"\"<>|?*") != npos || rest.find(L"\\\\") != npos)
        return {};
    return path;
}

// True for a UNC path (the long form with the UNC prefix included) or a file on a drive letter whose root is a remote
// drive. Device paths that start with two slashes and a question mark or dot are not network paths.
bool IsNetworkPath(std::wstring_view path) {
    if (path.size() >= 8 && Folded(path.substr(0, 8)) == L"\\\\?\\unc\\") return true;
    if (path.size() >= 3 && path.substr(0, 2) == L"\\\\") return path[2] != L'?' && path[2] != L'.';
    if (path.size() >= 2 && path[1] == L':' && iswalpha(path[0])) {
        const wchar_t root[] = {path[0], L':', L'\\', L'\0'};
        return GetDriveTypeW(root) == DRIVE_REMOTE;
    }
    return false;
}

std::wstring Root(const Server& server) { return server.kind == Kind::Upnp ? L"0" : server.id; }

// Text for the server list: the name and the kind of place. The kind texts are only marked here and translated when
// shown.
std::wstring Label(const Server& server) {
    const wchar_t* kind = server.kind == Kind::Upnp ? TrNoop(L"Media server (DLNA)")
                          : server.mapped           ? TrNoop(L"Mapped drive")
                          : IsComputerPath(server.id) ? TrNoop(L"Windows computer")
                                                      : TrNoop(L"Shared folder");
    return server.name + L" \u2014 " + Tr(kind);
}

// Access and sign-in errors get a hint to open the place once in File Explorer, which is where Windows asks for
// credentials. Otherwise the message of the server is shown, or the raw error code when there is none.
std::wstring ErrorText(const Listing& listing) {
    const DWORD code = HRESULT_FACILITY(listing.error) == FACILITY_WIN32 ? HRESULT_CODE(listing.error) : 0;
    if (code == ERROR_ACCESS_DENIED || code == ERROR_LOGON_FAILURE || code == ERROR_SESSION_CREDENTIAL_CONFLICT ||
        code == ERROR_NOT_AUTHENTICATED)
        return Tr(L"Access denied. Open this location once in File Explorer to sign in, then try again.");
    if (!listing.message.empty()) return TrFormat(L"The server answered: %ls", listing.message.c_str());
    return TrFormat(L"This location cannot be read (error 0x%08lX).", static_cast<unsigned long>(listing.error));
}

// A test hook, when installed, answers instead of the network.
std::vector<Server> Discover(Kind kind, std::wstring& error) {
    if (const Discovery discovery = g_discovery.load()) return discovery(kind, error);
    return kind == Kind::Upnp ? DiscoverUpnp(error) : DiscoverWindows(error);
}

Server ShareServer(std::wstring_view normalizedPath) {
    Server server;
    server.kind = Kind::Windows;
    server.id = normalizedPath;
    server.name = normalizedPath;
    server.added = true;
    return server;
}

// UPnP lists are returned with folders first and the server's own order kept inside each group.
Listing Browse(const Server& server, std::wstring_view node, const std::atomic<bool>& cancel) {
    if (server.kind == Kind::Windows) return IsComputerPath(node) ? Shares(std::wstring(node)) : BrowseFolder(std::wstring(node), cancel);
    Listing listing = Pages(server, false, node, {}, kMaxEntries, cancel);
    std::stable_partition(listing.entries.begin(), listing.entries.end(), [](const Entry& entry) { return entry.folder; });
    return listing;
}

Listing Search(const Server& server, std::wstring_view node, std::wstring_view text, const std::atomic<bool>& cancel) {
    if (server.kind == Kind::Windows) return SearchWindows(std::wstring(node), text, cancel);
    return SearchUpnp(server, node, text, cancel);
}

void SetDiscovery(Discovery discovery) { g_discovery = discovery; }

} // namespace maximus_studio::netmedia
