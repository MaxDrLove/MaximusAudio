#include "StudioPages.h"
#include "StudioLayout.h"
#include "Casting.h"
#include "ExternalMedia.h"
#include "IptvLists.h"
#include "IptvUpdate.h"
#include "Karaoke.h"
#include "LocalMedia.h"
#include "MediaDownload.h"
#include "MediaFormats.h"
#include "MediaLinks.h"
#include "MediaMetadata.h"
#include "MediaTags.h"
#include "NetworkMedia.h"
#include "OnlineServices.h"
#include "OpenCatalogs.h"
#include "ProxyPool.h"
#include "RadioUpdate.h"
#include "StreamRelay.h"
#include "Subtitles.h"
#include "TagEditor.h"
#include "UnicodeText.h"
#include "VideoPanel.h"
#include "WebPlayer.h"

#include <audiosessiontypes.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <mfapi.h>
#ifdef GetCurrentTime
#undef GetCurrentTime // winbase.h macro that would rename IMFMediaEngine::GetCurrentTime
#endif
#include <mfmediaengine.h>
#include <propsys.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <filesystem>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <utility>

namespace maximus_studio::pages {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

constexpr UINT WM_APP_PLAYER_EVENT = WM_APP + 21; // wParam: Media Engine event, lParam: engine generation
constexpr UINT WM_APP_STATIONS = WM_APP + 22;
constexpr UINT WM_APP_PLAYLIST = WM_APP + 23;
constexpr UINT WM_APP_SEARCH = WM_APP + 25;
constexpr UINT WM_APP_CHANNELS = WM_APP + 26;
constexpr UINT WM_APP_SCAN = WM_APP + 27;
constexpr UINT WM_APP_CAST = WM_APP + 28;
constexpr UINT WM_APP_WEB = WM_APP + 29;
constexpr UINT WM_APP_LINK_TEST = WM_APP + 31;
constexpr UINT WM_APP_NETWORK = WM_APP + 33;
constexpr UINT WM_APP_IPTV_UPDATE = WM_APP + 34;   // lParam: ListUpdate
constexpr UINT WM_APP_IPTV_PROGRESS = WM_APP + 35; // wParam: update token (a TV list or the radio)
constexpr UINT WM_APP_RADIO_UPDATE = WM_APP + 36;  // lParam: RadioUpdate
constexpr UINT WM_APP_LOCAL = WM_APP + 42;         // lParam: LocalBatch
constexpr UINT WM_APP_RECORD_DONE = WM_APP + 43;
constexpr UINT_PTR kPlayerTimer = 1;
constexpr UINT kPlayerTickMs = 250;
constexpr UINT_PTR kDrivesTimer = 2; // drive plugged or removed: list reloaded once the volume is ready
constexpr UINT kDrivesDelayMs = 1000;
constexpr ULONGLONG kLocalFreshMs = 10 * 60 * 1000; // This computer: a list searched less than that ago is shown again as it was
constexpr UINT_PTR kSearchTimer = 3; // search as you type: runs once the text has rested for online::kTypedDelayMs
constexpr ULONGLONG kProgressMs = 150; // list update: shortest interval between two progress messages
constexpr int kPositionRange = 1000;
constexpr int kStationLimit = 60;
constexpr int kUpdateStations = 300; // radio update: stations asked of the directory, then tested
constexpr size_t kWebPlaylistBytes = 512u << 10;
constexpr size_t kFilePlaylistBytes = 1u << 20;
constexpr size_t kChannelListBytes = 16u << 20;
constexpr size_t kQueueLimit = 1000;
constexpr size_t kWebEventLimit = 64;
constexpr int kDiscoveryMs = 2500;
constexpr wchar_t kPlayerKey[] = L"Software\\MaximusAudio\\Player";

enum class Source { Radio, Tv, YouTube, SoundCloud, Twitch, Podcasts, Audius, Archive, Local, External, Network, Queue };
constexpr const wchar_t* kSources[] = {TrNoop(L"Radio"), TrNoop(L"TV and IPTV"), L"YouTube", L"SoundCloud", L"Twitch",
                                       TrNoop(L"Podcasts"), L"Audius", L"Internet Archive", TrNoop(L"This computer"),
                                       TrNoop(L"External media"), TrNoop(L"Network"), TrNoop(L"Play queue")};
constexpr const wchar_t* kTwitchKinds[] = {TrNoop(L"Channels"), TrNoop(L"Clips"), TrNoop(L"Videos")};

// Online services (official players) and open catalogs (Media Engine): searched, their results kept in `found`.
bool IsService(Source source) { return source >= Source::YouTube && source <= Source::Archive; }
size_t ServiceIndex(Source source) { return static_cast<size_t>(source) - static_cast<size_t>(Source::YouTube); }
constexpr size_t kServiceCount = static_cast<size_t>(Source::Archive) - static_cast<size_t>(Source::YouTube) + 1;
online::Service ServiceOf(Source source) {
    switch (source) {
    case Source::YouTube: return online::Service::YouTube;
    case Source::SoundCloud: return online::Service::SoundCloud;
    case Source::Twitch: return online::Service::Twitch;
    case Source::Podcasts: return online::Service::Podcasts;
    case Source::Audius: return online::Service::Audius;
    case Source::Archive: return online::Service::Archive;
    default: return online::Service::None;
    }
}
bool IsCatalog(Source source) { return online::IsCatalog(ServiceOf(source)); }
const wchar_t* SourceName(Source source) { return Tr(kSources[static_cast<size_t>(source)]); }

struct Genre {
    const wchar_t* label;
    const wchar_t* key; // nullptr: local favorites; "": most listened stations, no filter
    const wchar_t* value;
};
constexpr Genre kGenres[] = {
    {TrNoop(L"Favorites"), nullptr, nullptr},    {TrNoop(L"Popular"), L"", L""},
    {TrNoop(L"Pop"), L"tag", L"pop"},            {TrNoop(L"Rock"), L"tag", L"rock"},
    {TrNoop(L"Jazz"), L"tag", L"jazz"},          {TrNoop(L"Classical"), L"tag", L"classical"},
    {TrNoop(L"Electronic"), L"tag", L"electronic"}, {TrNoop(L"Hip hop"), L"tag", L"hip-hop"},
    {TrNoop(L"Dance"), L"tag", L"dance"},        {TrNoop(L"Chillout"), L"tag", L"chillout"},
    {TrNoop(L"Country"), L"tag", L"country"},    {TrNoop(L"Blues"), L"tag", L"blues"},
    {TrNoop(L"Metal"), L"tag", L"metal"},        {TrNoop(L"Reggae"), L"tag", L"reggae"},
    {TrNoop(L"Latin"), L"tag", L"latin"},        {TrNoop(L"Oldies"), L"tag", L"oldies"},
    {TrNoop(L"News"), L"tag", L"news"},          {TrNoop(L"Talk"), L"tag", L"talk"},
    {TrNoop(L"French"), L"language", L"french"},
    {TrNoop(L"Quebec"), L"state", L"Quebec"},    {TrNoop(L"Canada"), L"countrycode", L"CA"},
    {TrNoop(L"France"), L"countrycode", L"FR"},
    {TrNoop(L"1960s"), L"tag", L"60s"},          {TrNoop(L"1970s"), L"tag", L"70s"},
    {TrNoop(L"1980s"), L"tag", L"80s"},          {TrNoop(L"1990s"), L"tag", L"90s"},
    {TrNoop(L"2000s"), L"tag", L"2000s"},        {TrNoop(L"2010s"), L"tag", L"2010s"},
    {TrNoop(L"Classic rock"), L"tag", L"classic rock"}, {TrNoop(L"Alternative"), L"tag", L"alternative"},
    {TrNoop(L"Indie"), L"tag", L"indie"},        {TrNoop(L"Folk"), L"tag", L"folk"},
    {TrNoop(L"Soul"), L"tag", L"soul"},          {TrNoop(L"Funk"), L"tag", L"funk"},
    {TrNoop(L"Disco"), L"tag", L"disco"},        {TrNoop(L"House"), L"tag", L"house"},
    {TrNoop(L"Techno"), L"tag", L"techno"},      {TrNoop(L"Ambient"), L"tag", L"ambient"}};

// Called on a Media Foundation thread: only relays to the page. Detach() cuts the relay before the engine stops;
// the generation drops events from an engine that was already replaced.
class EngineNotify final : public IMFMediaEngineNotify {
public:
    EngineNotify(HWND target, LPARAM generation) : target_(target), generation_(generation) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *object = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG count = --references_;
        if (!count) delete this;
        return count;
    }
    STDMETHODIMP EventNotify(DWORD event, DWORD_PTR param1, DWORD) override {
        if (event == MF_MEDIA_ENGINE_EVENT_NOTIFYSTABLESTATE) {
            SetEvent(reinterpret_cast<HANDLE>(param1));
            return S_OK;
        }
        if (const HWND target = target_.load()) PostMessageW(target, WM_APP_PLAYER_EVENT, event, generation_);
        return S_OK;
    }
    void Detach() { target_.store(nullptr); }

private:
    ~EngineNotify() = default;
    std::atomic<ULONG> references_{1};
    std::atomic<HWND> target_;
    const LPARAM generation_;
};

struct Item {
    std::wstring title, url, artist, album;
    std::wstring label;
    std::wstring uuid;
    std::wstring page;   // web page of an open catalog result (Website), when `url` is the media itself
    double duration = 0.0;
    bool live = false;
    bool radio = false; // playback origin, independent of the library the user is browsing
    size_t origin = 0;   // index in the source collection (play queue)
    unsigned depth = 0;  // nested playlists: prevents cycles and endless opening
    enum class Nav { None, Open, Up } nav = Nav::None; // Network list: a folder to open, or the way back
    std::wstring node;                                 // Network list: the folder to open
};

// Where the next item comes from: the library list (channels, files, results) or the play queue.
enum class Context { None, List, Queue };

struct WebEvent {
    enum class Kind { State, Failed, FullScreen } kind = Kind::State;
    online::WebState state;
    HRESULT error = S_OK;
    bool full = false;
};

// An entry of the TV list combo: a list added by the user (name, link) or a Free-TV list (slug; empty = every country).
struct TvList {
    std::wstring name, link, slug;
    bool builtin = false;
};

// A folder opened in the Network list: what the server calls it, and its name in the breadcrumb.
struct NetStep {
    std::wstring node, title;
};

// The update of a TV list running on its thread: cancelled from here, its progress read from here.
struct UpdateJob {
    iptv::UpdateProgress progress;
    std::atomic<ULONGLONG> shown{0}; // tick of the last progress message posted
    bool favorites = false;          // the radio favorites are being refreshed: they must not change meanwhile
};

// The worker owns the file until it has flushed and renamed it. Only read its result after joining.
struct RadioRecording {
    download::Progress progress;
    std::filesystem::path saved;
    HRESULT result = E_PENDING;
    std::thread worker;
    std::optional<Clock::time_point> started;
    LPARAM generation = 0;
};

struct PlayerView {
    ComPtr<IMFMediaEngine> engine;
    ComPtr<EngineNotify> notify;
    ComPtr<IMFDXGIDeviceManager> dxgi;
    bool dxgiTried = false;
    bool mfStarted = false;
    LPARAM generation = 0;
    bool loaded = false;
    bool video = false;
    bool seeking = false;
    RECT videoRect{};
    std::unique_ptr<web::Player> web;
    online::ServiceLink webLink;
    bool webActive = false;
    bool webReady = false;
    unsigned webGeneration = 0;
    std::deque<WebEvent> webEvents;
    online::WebState webState;
    Clock::time_point webStateAt{};
    Item current;
    std::wstring engineUrl;
    bool viaProxy = false;
    std::wstring requested; // link asked for: playlist or item (the Play / Pause button recognizes it)
    std::vector<Item> entries;
    size_t entry = 0;
    Context context = Context::None;
    std::vector<Item> list;
    ptrdiff_t index = -1;
    bool autoAdvance = false;
    int volume = 80;
    int savedVolume = 80;
    std::wstring playLabel;
    std::unique_ptr<RadioRecording> recording;
    bool detachedShown = false;
    bool compact = false; // overlay video window opened by the studio (Player page hidden)
    Source source = Source::Radio;
    std::wstring server;
    std::vector<TvList> tvLists;
    std::wstring tvChoice; // key of the list shown last, as stored in the registry
    std::shared_ptr<UpdateJob> update; // the update of the list shown, while it runs
    unsigned updateToken = 0;
    std::vector<external::Drive> drives;
    std::vector<local::Place> places;              // This computer: the choices of the place list
    std::vector<std::filesystem::path> localFiles; // This computer: what the search found (kept, with its place, while it is fresh)
    std::wstring localPlace;                       // This computer: the place searched (empty: the entire computer)
    ULONGLONG localAt = 0;                         // This computer: tick count when the search ended; 0 while it runs or was cut
    std::vector<media::Station> stations;
    bool favorites = true;
    std::vector<media::Entry> channels;
    std::vector<online::SearchResult> found[kServiceCount];
    std::vector<std::filesystem::path> files;
    std::vector<Item> queue;
    std::vector<Item> rows;
    std::wstring hint; // single message in the empty list of an online service: waiting, no result, error
    unsigned searchToken = 0, playlistToken = 0, channelToken = 0, scanToken = 0, castToken = 0;
    std::shared_ptr<std::atomic<bool>> scanCancel;
    std::vector<netmedia::Server> netServers; // found on the network, then typed by the user: the order of the combo
    std::wstring netServer;                   // id of the server shown
    std::wstring netShown;                    // what the combo lists now: refilled only when it changes
    std::vector<NetStep> netTrail;            // folders opened, the server itself first
    std::vector<netmedia::Entry> netEntries;  // content of the folder shown
    std::vector<netmedia::Entry> netFound;    // result of the last search, shown while netResults is set
    bool netResults = false;
    std::wstring netSelect;                   // folder to select again once its parent is listed
    unsigned netToken = 0, netScanToken = 0;
    int netPending = 0;                       // discoveries still running
    std::shared_ptr<std::atomic<bool>> netCancel;
    bool testingLink = false;
    std::wstring resumeUrl; // file whose tags were just edited: it starts again at resumeAt, paused if it was
    double resumeAt = 0.0;
    bool resumePaused = false;
    std::vector<subtitles::Cue> cues;
    std::vector<cast::Renderer> renderers;
    std::optional<cast::Renderer> casting;
    cast::FileServer fileServer;
    bool castBusy = false;
    bool closing = false;
    bool visible = false;
};

struct StationsResult {
    unsigned token = 0;
    HRESULT error = S_OK;
    std::wstring server;
    std::vector<media::Station> stations;
};

struct PlaylistResult {
    unsigned token = 0;
    HRESULT error = S_OK;
    Item item;
    media::Playlist playlist;
};

struct SearchReply {
    unsigned token = 0;
    Source source = Source::YouTube;
    HRESULT error = S_OK;
    std::wstring message, query;
    std::vector<online::SearchResult> results;
};

struct ChannelsResult {
    unsigned token = 0;
    HRESULT error = S_OK;
    std::wstring name, link;
    std::wstring base;
    bool adding = false;
    bool cached = false; // read from the copy saved on this computer: the list could not be downloaded
    bool checked = false; // the copy left by the last update, written at `tested`
    FILETIME tested{};
    media::Playlist playlist;
};

struct ListUpdate {
    unsigned token = 0;
    iptv::UpdateResult result;
};

struct RadioUpdate {
    unsigned token = 0;
    bool favorites = false; // the favorites were refreshed; else a search of the directory was tested
    radio::Result result;
};

struct LinkTest {
    std::wstring link;
    DWORD status = 0;
    HRESULT error = S_OK;
};

struct ScanReply {
    unsigned token = 0;
    std::wstring drive;
    external::ScanResult result;
};

// What the search of This computer has found since the previous message.
struct LocalBatch {
    unsigned token = 0;
    std::vector<std::filesystem::path> files;
    bool done = false;
    bool truncated = false; // done: the limit of files was reached
};

struct CastReply {
    unsigned token = 0;
    bool discovery = false;
    HRESULT error = S_OK;
    std::wstring message;
    std::vector<cast::Renderer> renderers;
    cast::Renderer renderer;
};

struct NetworkReply {
    unsigned token = 0;
    bool discovery = false;
    netmedia::Kind kind = netmedia::Kind::Upnp;
    std::vector<netmedia::Server> servers;
    std::wstring server;         // id of the server that was opened or searched
    std::vector<NetStep> trail;  // opened: the folders the page shows once the listing is read
    bool search = false;
    netmedia::Listing listing;
};

PlayerView* ViewOf(HWND dlg) { return reinterpret_cast<PlayerView*>(GetWindowLongPtrW(dlg, DWLP_USER)); }

std::wstring Text(HWND dlg, int id) {
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(GetDlgItem(dlg, id))) + 1, L'\0');
    text.resize(static_cast<size_t>(GetDlgItemTextW(dlg, id, text.data(), static_cast<int>(text.size()))));
    return text;
}

void SetText(HWND dlg, int id, const std::wstring& text) {
    if (Text(dlg, id) != text) SetDlgItemTextW(dlg, id, text.c_str());
}

void SetStatus(HWND dlg, const std::wstring& text) { SetText(dlg, IDC_PLAYER_STATUS, text); }

std::wstring Trim(std::wstring text) {
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return {};
    return text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1);
}

HRESULT HttpError(DWORD status) { return MAKE_HRESULT(SEVERITY_ERROR, FACILITY_HTTP, status); }

std::wstring PlaylistError(HRESULT hr) {
    if (HRESULT_FACILITY(hr) == FACILITY_HTTP)
        return TrFormat(L"Link unavailable (HTTP %lu).", static_cast<unsigned long>(HRESULT_CODE(hr)));
    return TrFormat(L"Playlist unavailable (0x%08lX).", static_cast<unsigned long>(hr));
}

std::wstring HexCode(HRESULT hr) {
    wchar_t text[16]{};
    swprintf_s(text, L"0x%08lX", static_cast<unsigned long>(hr));
    return text;
}

// The work runs on a detached thread: nothing may leave it (a std::bad_alloc while reading hostile data would end the process).
bool StartThread(auto&& work) {
    try {
        std::thread([task = std::forward<decltype(work)>(work)]() mutable {
            try {
                task();
            } catch (...) {
                OutputDebugStringW(L"Maximus Audio: a Player worker stopped on an exception.\n");
            }
        }).detach();
        return true;
    } catch (...) {
        return false;
    }
}

// A worker-thread result: freed by the page, or here if the page no longer exists.
template <typename T>
void PostResult(HWND dlg, UINT message, std::unique_ptr<T> result) {
    if (PostMessageW(dlg, message, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
}

bool Launch(HWND dlg, const std::wstring& target) {
    if (target != cast::kCastSettingsUri && !media::IsWebLink(target)) {
        Notice(dlg, Tr(L"Invalid or unsupported link."));
        return false;
    }
    const auto code = reinterpret_cast<INT_PTR>(
        ShellExecuteW(GetAncestor(dlg, GA_ROOT), L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (code > 32) return true;
    Notice(dlg, TrFormat(L"Playback error 0x%08lX.", static_cast<unsigned long>(HRESULT_FROM_WIN32(GetLastError()))));
    return false;
}

HRESULT ReadSmallFile(const std::wstring& path, std::string& bytes, size_t limit) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    HRESULT hr = S_OK;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size)) hr = HRESULT_FROM_WIN32(GetLastError());
    else if (static_cast<unsigned long long>(size.QuadPart) > limit) hr = HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    else {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) hr = HRESULT_FROM_WIN32(GetLastError());
        bytes.resize(read);
    }
    CloseHandle(file);
    return hr;
}

using media::LocalPath;

HRESULT ReadMediaUrl(const std::wstring& link, net::HttpResult& http, size_t limit, net::HttpRequest::MediaRead mode) {
    if (!media::IsWebLink(link)) return E_INVALIDARG;
    const HRESULT hr = net::HttpSend({.url = link, .maxBytes = limit, .mediaRead = mode}, http);
    if (FAILED(hr)) return hr;
    if (http.status < 200 || http.status >= 300) return HttpError(http.status);
    return media::IsWebLink(http.finalUrl) ? S_OK : E_INVALIDARG;
}

void TestLink(HWND dlg, PlayerView& view) {
    if (view.testingLink) return;
    const auto link = media::NormalizeLink(Text(dlg, IDC_PLAYER_URL));
    const auto local = LocalPath(link);
    if (local.empty() && !media::IsWebLink(link)) {
        Notice(dlg, Tr(L"Test an HTTP(S) link or a local file. For other streams, use Play."));
        return;
    }
    Notice(dlg, Tr(L"Testing the selected link…"));
    view.testingLink = true;
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_TEST_LINK), FALSE);
    if (StartThread([dlg, link, local] {
        auto result = std::make_unique<LinkTest>();
        result->link = link;
        if (local.empty()) {
            net::HttpResult http;
            result->error = ReadMediaUrl(link, http, 1, net::HttpRequest::MediaRead::Probe);
            result->status = http.status;
        } else {
            const HANDLE file = CreateFileW(local.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) result->error = HRESULT_FROM_WIN32(GetLastError());
            else {
                char byte = 0;
                DWORD read = 0;
                if (GetFileType(file) != FILE_TYPE_DISK) result->error = E_INVALIDARG;
                else if (!ReadFile(file, &byte, 1, &read, nullptr)) result->error = HRESULT_FROM_WIN32(GetLastError());
                else if (!read) result->error = HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
                CloseHandle(file);
            }
        }
        PostResult(dlg, WM_APP_LINK_TEST, std::move(result));
    })) return;
    view.testingLink = false;
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_TEST_LINK), TRUE);
    Notice(dlg, TrFormat(L"Link test failed (0x%08lX).", static_cast<unsigned long>(E_OUTOFMEMORY)));
}

// The values of a tag field: "A; B" when there are several.
std::wstring TagValue(const tags::Info& info, std::wstring_view name) {
    for (const tags::Field& field : info.fields) {
        if (field.name != name) continue;
        std::wstring text;
        for (const std::wstring& value : field.values) {
            if (!text.empty()) text += L"; ";
            text += value;
        }
        return text;
    }
    return {};
}

// Title, artist and album of a local file, and its lyrics tag if `lyrics` is given. TagLib reads every tag format
// (MediaTags.h); the Windows property handlers cover what it does not know.
void ReadTags(const std::wstring& path, Item& item, std::wstring* lyrics = nullptr) {
    tags::Info info;
    if (tags::Supports(path) && tags::Read(path, info, {.pictures = false, .audio = false}) == tags::Status::Ok) {
        if (std::wstring title = TagValue(info, L"TITLE"); !title.empty()) item.title = std::move(title);
        if (std::wstring artist = TagValue(info, L"ARTIST"); !artist.empty()) item.artist = std::move(artist);
        if (std::wstring album = TagValue(info, L"ALBUM"); !album.empty()) item.album = std::move(album);
        if (lyrics)
            for (const tags::Field& field : info.fields)
                if (field.name == L"LYRICS" && !field.values.empty()) *lyrics = field.values.front();
        return;
    }
    ComPtr<IPropertyStore> store;
    if (FAILED(SHGetPropertyStoreFromParsingName(path.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&store)))) return;
    const auto read = [&](const wchar_t* name) {
        std::wstring text;
        PROPERTYKEY key{};
        if (FAILED(PSGetPropertyKeyFromName(name, &key))) return text;
        PROPVARIANT value;
        PropVariantInit(&value);
        if (SUCCEEDED(store->GetValue(key, &value)) && value.vt != VT_EMPTY) {
            PWSTR string = nullptr;
            if (SUCCEEDED(PropVariantToStringAlloc(value, &string)) && string) {
                text = string;
                CoTaskMemFree(string);
            }
        }
        PropVariantClear(&value);
        return text;
    };
    if (std::wstring title = read(L"System.Title"); !title.empty()) item.title = std::move(title);
    if (std::wstring artist = read(L"System.Music.Artist"); !artist.empty()) item.artist = std::move(artist);
    if (std::wstring album = read(L"System.Music.AlbumTitle"); !album.empty()) item.album = std::move(album);
}

std::vector<std::vector<std::wstring>> ReadRecords(const wchar_t* value) {
    std::vector<std::vector<std::wstring>> records;
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kPlayerKey, value, RRF_RT_REG_MULTI_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS)
        return records;
    std::wstring data(size / sizeof(wchar_t) + 2, L'\0');
    size = static_cast<DWORD>(data.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, kPlayerKey, value, RRF_RT_REG_MULTI_SZ, nullptr, data.data(), &size) != ERROR_SUCCESS)
        return records;
    for (size_t start = 0; start < data.size() && data[start];) {
        const size_t end = data.find(L'\0', start);
        const std::wstring_view line(data.data() + start, (end == std::wstring::npos ? data.size() : end) - start);
        std::vector<std::wstring> fields;
        for (size_t from = 0;;) {
            const size_t tab = line.find(L'\t', from);
            fields.emplace_back(line.substr(from, tab == std::wstring_view::npos ? std::wstring_view::npos : tab - from));
            if (tab == std::wstring_view::npos) break;
            from = tab + 1;
        }
        records.push_back(std::move(fields));
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    return records;
}

LSTATUS WriteRecords(const wchar_t* value, const std::vector<std::vector<std::wstring>>& records) {
    if (records.empty()) {
        const LSTATUS status = RegDeleteKeyValueW(HKEY_CURRENT_USER, kPlayerKey, value);
        return status == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : status;
    }
    std::wstring data;
    for (const auto& fields : records) {
        for (size_t i = 0; i < fields.size(); ++i) {
            std::wstring field = fields[i];
            std::replace_if(field.begin(), field.end(), [](wchar_t c) { return c == L'\t' || c == L'\0'; }, L' ');
            if (i) data += L'\t';
            data += field;
        }
        data += L'\0';
    }
    data += L'\0';
    return RegSetKeyValueW(HKEY_CURRENT_USER, kPlayerKey, value, REG_MULTI_SZ, data.c_str(),
                           static_cast<DWORD>(data.size() * sizeof(wchar_t)));
}

std::vector<media::Station> ReadFavorites() {
    std::vector<media::Station> favorites;
    for (auto& fields : ReadRecords(L"Favorites")) {
        if (fields.size() < 2 || fields[1].empty()) continue;
        media::Station station;
        station.name = std::move(fields[0]);
        station.url = std::move(fields[1]);
        if (fields.size() > 2) station.uuid = std::move(fields[2]);
        favorites.push_back(std::move(station));
    }
    return favorites;
}

LSTATUS WriteFavorites(const std::vector<media::Station>& favorites) {
    std::vector<std::vector<std::wstring>> records;
    for (const auto& station : favorites) records.push_back({station.name, station.url, station.uuid});
    return WriteRecords(L"Favorites", records);
}

std::vector<std::pair<std::wstring, std::wstring>> ReadIptv() {
    std::vector<std::pair<std::wstring, std::wstring>> lists;
    for (auto& fields : ReadRecords(L"IptvLists"))
        if (fields.size() >= 2 && !fields[1].empty()) lists.emplace_back(std::move(fields[0]), std::move(fields[1]));
    return lists;
}

LSTATUS WriteIptv(const std::vector<std::pair<std::wstring, std::wstring>>& lists) {
    std::vector<std::vector<std::wstring>> records;
    for (const auto& [name, link] : lists) records.push_back({name, link});
    return WriteRecords(L"IptvLists", records);
}

// Shared folders typed by the user (Network source), as NormalizeShare writes them.
std::vector<std::wstring> ReadShares() {
    std::vector<std::wstring> shares;
    for (const auto& fields : ReadRecords(L"NetworkShares")) {
        std::wstring path = netmedia::NormalizeShare(fields.front());
        if (!path.empty() && std::none_of(shares.begin(), shares.end(), [&](const std::wstring& other) { return _wcsicmp(other.c_str(), path.c_str()) == 0; }))
            shares.push_back(std::move(path));
    }
    return shares;
}

LSTATUS WriteShares(const std::vector<std::wstring>& shares) {
    std::vector<std::vector<std::wstring>> records;
    for (const auto& path : shares) records.push_back({path});
    return WriteRecords(L"NetworkShares", records);
}

// What identifies a list in the registry: the address of a list added by the user, "free-tv:<slug>" for a Free-TV list.
std::wstring TvKey(const TvList& list) {
    return list.builtin ? L"free-tv:" + (list.slug.empty() ? std::wstring(L"all") : list.slug) : list.link;
}

std::wstring ReadListChoice() {
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kPlayerKey, L"IptvList", RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS ||
        size < sizeof(wchar_t)) return {};
    std::wstring value(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, kPlayerKey, L"IptvList", RRF_RT_REG_SZ, nullptr, value.data(), &size) != ERROR_SUCCESS) return {};
    value.resize(wcslen(value.c_str()));
    return value;
}

LSTATUS WriteListChoice(const std::wstring& key) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, kPlayerKey, L"IptvList", REG_SZ, key.c_str(),
                           static_cast<DWORD>((key.size() + 1) * sizeof(wchar_t)));
}

int ReadVolume() {
    DWORD value = 80, size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kPlayerKey, L"Volume", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS) value = 80;
    return static_cast<int>(std::min<DWORD>(value, 100));
}

// Writes only a changed volume: opening and closing the studio must not create a registry value.
void SaveVolume(PlayerView& view) {
    if (view.volume == view.savedVolume) return;
    const DWORD value = static_cast<DWORD>(std::clamp(view.volume, 0, 100));
    if (RegSetKeyValueW(HKEY_CURRENT_USER, kPlayerKey, L"Volume", REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS)
        view.savedVolume = view.volume;
}

HWND Panel(HWND dlg) { return GetDlgItem(dlg, IDC_PLAYER_VIDEO); }

bool Playing(const PlayerView& view) {
    if (view.engine) return !view.engine->IsPaused() && !view.engine->IsEnded();
    return view.webActive && view.webState.state == L"playing";
}

// The main window stays opaque while a picture shows in the studio (see HoldOpaque in StudioPages.h).
void UpdateOpaque(HWND dlg, const PlayerView& view) {
    if (view.closing) return;
    const HWND panel = Panel(dlg);
    HoldOpaque(dlg, view.visible && video::Picture(panel) && !video::Window(panel));
}

online::Viewport PanelViewport(HWND panel) {
    RECT client{};
    GetClientRect(panel, &client);
    const int dpi = static_cast<int>(GetDpiForWindow(panel));
    return {MulDiv(client.right, 96, dpi), MulDiv(client.bottom, 96, dpi)};
}

// A web player that is playing or about to play (the page autoplays when it opens).
bool WebSounding(const PlayerView& view) {
    const std::wstring& state = view.webState.state;
    return view.webActive && (state.empty() || state == L"ready" || state == L"playing" || state == L"buffering");
}

// Official players have size requirements (online::FitsPanel): if the panel is too small the player moves to the video
// window, normal size on this page or compact (overlay) on another page. False if that window could not open.
bool PlaceWebPlayer(HWND dlg, PlayerView& view, online::Service service) {
    const HWND panel = Panel(dlg);
    const online::Viewport minimum = online::MinimumViewport(service);
    video::SetMinimumPicture(panel, {minimum.width, minimum.height});
    const bool fits = online::FitsPanel(service, PanelViewport(panel), view.visible);
    if (video::Window(panel)) {
        if (view.compact && fits && !video::FullScreen(panel)) {
            view.compact = false;
            video::Attach(panel);
        }
        return true;
    }
    if (fits) return true;
    const online::Viewport compact = online::CompactViewport(service);
    if (!video::Detach(panel, view.visible ? SIZE{} : SIZE{compact.width, compact.height})) return false;
    view.compact = !view.visible;
    return true;
}

void SetGlyph(HWND dlg, int id, wchar_t glyph) {
    if (const StudioState* state = StateOf(dlg)) state->look.SetGlyph(GetDlgItem(dlg, id), glyph);
}

void SetButton(HWND dlg, int id, const std::wstring& label, wchar_t glyph) {
    SetText(dlg, id, label);
    SetGlyph(dlg, id, glyph);
}

const netmedia::Server* FindServer(const PlayerView& view, const std::wstring& id) {
    const auto found = std::find_if(view.netServers.begin(), view.netServers.end(), [&](const netmedia::Server& server) { return server.id == id; });
    return found == view.netServers.end() ? nullptr : &*found;
}

double EngineDuration(const PlayerView& view) {
    const double duration = view.engine ? view.engine->GetDuration() : std::nan("");
    return std::isfinite(duration) && duration > 0 ? duration : 0.0;
}

bool CanRecord(const PlayerView& view) {
    return view.source == Source::Radio && view.current.radio && view.engine && view.loaded && Playing(view) &&
           !view.video && !view.casting && !view.viaProxy && (view.current.live || EngineDuration(view) == 0) &&
           download::DirectLink(view.current.url);
}

void UpdateControls(HWND dlg, PlayerView& view) {
    const bool playing = Playing(view);
    const std::wstring label = playing ? Tr(L"Pause") : Tr(L"Play");
    if (label != view.playLabel) {
        view.playLabel = label;
        SetButton(dlg, IDC_PLAYER_PLAY, label, playing ? L'\uE769' : L'\uE768');
    }
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_STOP), view.engine || view.webActive || view.casting.has_value());
    const bool radio = view.source == Source::Radio && !view.video && !view.webActive;
    ShowWindow(GetDlgItem(dlg, IDC_PLAYER_RECORD), radio ? SW_SHOWNA : SW_HIDE);
    ShowWindow(GetDlgItem(dlg, IDC_PLAYER_SUBTITLES), radio ? SW_HIDE : SW_SHOWNA);
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_RECORD), view.recording ? !view.recording->progress.cancel.Cancelled() : CanRecord(view));
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_SUBTITLES), view.engine && view.video);
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_CAST), !view.castBusy);
    const HWND panel = Panel(dlg);
    const bool detached = video::Window(panel) != nullptr;
    if (detached != view.detachedShown || Text(dlg, IDC_PLAYER_DETACH).empty()) {
        view.detachedShown = detached;
        SetButton(dlg, IDC_PLAYER_DETACH, detached ? Tr(L"Attach") : Tr(L"Detach"), detached ? L'\uE73F' : L'\uE8A7');
    }
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_DETACH), detached || video::Picture(panel));
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_FULLSCREEN), video::Picture(panel));

    const int row = static_cast<int>(SendDlgItemMessageW(dlg, IDC_PLAYER_STATIONS, LB_GETCURSEL, 0, 0));
    bool remove = false, save = true, enqueue = true;
    switch (view.source) {
    case Source::Radio: remove = view.favorites && row >= 0; break;
    case Source::Tv: {
        const int list = Selected(dlg, IDC_PLAYER_GENRE);
        const bool chosen = list >= 0 && static_cast<size_t>(list) < view.tvLists.size();
        remove = chosen && !view.tvLists[static_cast<size_t>(list)].builtin; // Free-TV lists stay
        EnableWindow(GetDlgItem(dlg, IDC_PLAYER_UPDATE), chosen);
        break;
    }
    case Source::Local:
    case Source::External: remove = !view.rows.empty(); break;
    case Source::Network: {
        const netmedia::Server* server = FindServer(view, view.netServer);
        remove = server && server->added;
        enqueue = row < 0 || static_cast<size_t>(row) >= view.rows.size() || view.rows[static_cast<size_t>(row)].nav == Item::Nav::None;
        break;
    }
    case Source::Queue:
        remove = row >= 0;
        save = enqueue = !view.queue.empty();
        break;
    default: break;
    }
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_REMOVE), remove);
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_SAVE), save);
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_ENQUEUE), enqueue);
}

void StopRecording(PlayerView& view) {
    if (view.recording) view.recording->progress.cancel.Cancel();
}

void RecordingDone(HWND dlg, PlayerView& view) {
    auto job = std::move(view.recording);
    if (!job) return;
    job->worker.join();
    if (view.closing) return;
    SetButton(dlg, IDC_PLAYER_RECORD, Tr(L"Record"), L'\uE7C8');
    std::wstring message;
    if (job->result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED))
        message = Tr(L"This station does not provide a supported audio stream.");
    else if (FAILED(job->result) && job->result != HRESULT_FROM_WIN32(ERROR_CANCELLED))
        message = TrFormat(L"%ls: Windows error 0x%08lX.", Tr(L"Record"), static_cast<unsigned long>(job->result));
    if (!job->saved.empty()) {
        if (!message.empty()) message += L" ";
        message += TrFormat(L"Saved: %ls", job->saved.c_str());
    }
    if (!message.empty()) {
        // A new station owns the player status; report the previous recording in the studio footer.
        if (job->generation == view.generation) SetStatus(dlg, message);
        else Notice(dlg, message);
    } else if (job->generation == view.generation && view.engine && Playing(view)) {
        SetStatus(dlg, TrFormat(L"Playing: %ls", view.current.title.c_str()));
    }
    UpdateControls(dlg, view);
}

void ToggleRecording(HWND dlg, PlayerView& view) {
    if (view.recording) {
        StopRecording(view);
        UpdateControls(dlg, view);
        return;
    }
    if (!CanRecord(view)) return;
    auto job = std::make_unique<RadioRecording>();
    job->generation = view.generation;
    try {
        job->worker = std::thread([dlg, state = job.get(), url = view.current.url, title = view.current.title] {
            PWSTR music = nullptr;
            state->result = SHGetKnownFolderPath(FOLDERID_Music, KF_FLAG_DONT_VERIFY, nullptr, &music);
            if (SUCCEEDED(state->result)) {
                try {
                    state->result = download::RecordRadio(url, title, std::filesystem::path(music) / L"Radio",
                                                          state->progress, state->saved);
                } catch (const std::bad_alloc&) {
                    state->result = E_OUTOFMEMORY;
                } catch (const std::filesystem::filesystem_error& error) {
                    state->result = HRESULT_FROM_WIN32(error.code().value());
                }
            }
            CoTaskMemFree(music);
            PostMessageW(dlg, WM_APP_RECORD_DONE, 0, reinterpret_cast<LPARAM>(state));
        });
    } catch (const std::system_error& error) {
        SetStatus(dlg, TrFormat(L"%ls: Windows error 0x%08lX.", Tr(L"Record"), static_cast<unsigned long>(error.code().value())));
        return;
    }
    view.recording = std::move(job);
    SetButton(dlg, IDC_PLAYER_RECORD, Tr(L"Stop REC"), L'\uE71A');
    SetStatus(dlg, TrFormat(L"Connecting to %ls…", view.current.title.c_str()));
}

void CloseEngine(PlayerView& view) {
    StopRecording(view);
    ++view.generation;
    if (view.notify) view.notify->Detach();
    if (view.engine) view.engine->Shutdown();
    view.engine.Reset();
    view.notify.Reset();
    view.loaded = view.video = view.seeking = false;
    view.videoRect = {};
}

void StopWeb(PlayerView& view) {
    ++view.webGeneration;
    view.webEvents.clear();
    view.webState = {};
    if (view.web && view.webActive) view.web->Stop();
    view.webActive = view.webReady = false;
}

// The device is stopped on a worker thread: the SOAP command can block for several seconds.
void StopCasting(PlayerView& view) {
    ++view.castToken;
    view.fileServer.Close();
    if (!view.casting) return;
    StartThread([renderer = *view.casting] {
        std::wstring ignored;
        cast::Stop(renderer, ignored);
    });
    view.casting.reset();
}

// keepWindow: the overlay window stays open for the next item (PlayWeb repositions it).
void ResetMedia(HWND dlg, PlayerView& view, bool keepWindow = false) {
    StopCasting(view);
    CloseEngine(view);
    StopWeb(view);
    view.engineUrl.clear();
    view.viaProxy = false;
    view.cues.clear();
    const HWND panel = Panel(dlg);
    video::EnableSubtitles(panel, false);
    video::SetSubtitle(panel, L"");
    video::SetMinimumPicture(panel, {});
    if (view.compact && !keepWindow) {
        view.compact = false;
        video::Attach(panel);
    }
    KillTimer(dlg, kPlayerTimer);
    SendDlgItemMessageW(dlg, IDC_PLAYER_POSITION, TBM_SETPOS, TRUE, 0);
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_POSITION), FALSE);
    SetText(dlg, IDC_PLAYER_TIME, L"");
    video::ShowText(panel, Tr(L"Videos and online players appear here."));
    UpdateOpaque(dlg, view);
}

// Direct3D 11 device shared with Media Engine (hardware decoding, zero-copy rendering); tried once, else software decoding.
void CreateDxgi(PlayerView& view) {
    if (view.dxgiTried) return;
    view.dxgiTried = true;
    static constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                                   D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3};
    ComPtr<ID3D11Device> device;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                   static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device, nullptr, nullptr);
    ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(hr)) hr = device.As(&multithread);
    if (SUCCEEDED(hr)) multithread->SetMultithreadProtected(TRUE);
    UINT token = 0;
    ComPtr<IMFDXGIDeviceManager> manager;
    if (SUCCEEDED(hr)) hr = MFCreateDXGIDeviceManager(&token, &manager);
    if (SUCCEEDED(hr)) hr = manager->ResetDevice(device.Get(), token);
    if (SUCCEEDED(hr)) view.dxgi = std::move(manager);
}

HRESULT CreateEngine(HWND dlg, PlayerView& view, bool hardware) {
    if (!view.mfStarted) {
        const HRESULT hr = MFStartup(MF_VERSION); // full stack, network sources included
        if (FAILED(hr)) return hr;
        view.mfStarted = true;
    }
    if (hardware) CreateDxgi(view);
    ComPtr<IMFMediaEngineClassFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    ComPtr<IMFAttributes> attributes;
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attributes, 5);
    if (FAILED(hr)) return hr;
    view.notify.Attach(new (std::nothrow) EngineNotify(dlg, view.generation));
    if (!view.notify) return E_OUTOFMEMORY;
    hr = attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, view.notify.Get());
    if (SUCCEEDED(hr))
        hr = attributes->SetUINT64(MF_MEDIA_ENGINE_PLAYBACK_HWND, reinterpret_cast<UINT64>(video::Surface(Panel(dlg))));
    if (SUCCEEDED(hr) && hardware && view.dxgi) hr = attributes->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, view.dxgi.Get());
    if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_MEDIA_ENGINE_AUDIO_CATEGORY, AudioCategory_Media);
    if (SUCCEEDED(hr)) hr = factory->CreateInstance(0, attributes.Get(), &view.engine);
    return hr;
}

void FitVideo(HWND dlg, PlayerView& view, bool force) {
    if (!view.engine || !view.video) return;
    RECT client{};
    GetClientRect(video::Surface(Panel(dlg)), &client);
    if (!force && EqualRect(&client, &view.videoRect)) return;
    view.videoRect = client;
    ComPtr<IMFMediaEngineEx> engine;
    if (FAILED(view.engine.As(&engine))) return;
    const MFARGB black{0, 0, 0, 255};
    engine->UpdateVideoStream(nullptr, &client, &black);
}

bool EngineLive(const PlayerView& view) { return view.engine && view.loaded && std::isinf(view.engine->GetDuration()); }

bool WebLive(const PlayerView& view) {
    return view.webActive && (view.current.live || view.webLink.content == online::Content::Channel);
}

double CurrentDuration(const PlayerView& view) {
    if (view.engine) return EngineDuration(view);
    if (view.webActive && !WebLive(view) && std::isfinite(view.webState.duration) && view.webState.duration > 0)
        return view.webState.duration;
    return 0.0;
}

// Seekable ranges: empty for a live stream or a server without range requests.
bool Seekable(IMFMediaEngine& engine) {
    ComPtr<IMFMediaTimeRange> ranges;
    return SUCCEEDED(engine.GetSeekable(&ranges)) && ranges && ranges->GetLength() > 0;
}

// Current artist and title: file tags, or parsed from an "Artist - Title" video title.
media::TrackTitle CurrentTrack(const PlayerView& view) {
    if (view.webActive || view.current.artist.empty())
        return media::TrackFromTitle(view.current.title, view.current.artist);
    return {view.current.artist, view.current.title};
}

// The lyrics that come with a local track go to the karaoke at once: the .lrc file next to it, else the lyrics tag.
void ProvideLocalLyrics(const PlayerView& view, std::wstring embedded) {
    std::wstring text = lyrics::ReadSidecar(view.current.url);
    if (text.empty()) text = std::move(embedded);
    if (text.empty()) return;
    const media::TrackTitle track = CurrentTrack(view);
    karaoke::ProvideLyrics(track.artist, track.title, text);
}

void StartTrack(HWND dlg, PlayerView& view, Item item, std::wstring engineUrl = {}, bool viaProxy = false) {
    ResetMedia(dlg, view);
    std::wstring embedded; // lyrics tag of a local file
    bool local = false;
    if (const std::wstring path = LocalPath(item.url); !path.empty()) {
        item.url = path;
        local = !netmedia::IsNetworkPath(path); // a slow share must not freeze the page
        if (local) ReadTags(path, item, &embedded);
    }
    if (item.title.empty()) item.title = media::LinkTitle(item.url);
    view.current = std::move(item);
    view.engineUrl = engineUrl.empty() ? view.current.url : std::move(engineUrl);
    view.viaProxy = viaProxy;
    if (local) ProvideLocalLyrics(view, std::move(embedded));
    HRESULT hr = CreateEngine(dlg, view, true);
    if (FAILED(hr) && view.dxgi) { // graphics driver without video decoding: software engine
        CloseEngine(view);
        hr = CreateEngine(dlg, view, false);
    }
    if (SUCCEEDED(hr)) hr = view.engine->SetVolume(view.volume / 100.0);
    if (SUCCEEDED(hr)) {
        BSTR source = SysAllocString(view.engineUrl.c_str());
        hr = source ? view.engine->SetSource(source) : E_OUTOFMEMORY;
        SysFreeString(source);
    }
    if (SUCCEEDED(hr)) hr = view.engine->Play();
    if (FAILED(hr)) {
        CloseEngine(view);
        SetStatus(dlg, TrFormat(L"Playback error 0x%08lX.", static_cast<unsigned long>(hr)));
        UpdateControls(dlg, view);
        return;
    }
    video::ShowText(Panel(dlg), L"\u266A\n" + view.current.title);
    SetStatus(dlg, TrFormat(L"Connecting to %ls…", view.current.title.c_str()));
    SetTimer(dlg, kPlayerTimer, kPlayerTickMs, nullptr);
    UpdateControls(dlg, view);
}

void OpenItem(HWND dlg, PlayerView& view, Item item);

// A sub-list replaces its entry in the play list, keeping the following items.
void PlayEntries(HWND dlg, PlayerView& view, std::vector<media::Entry> entries, const Item& base) {
    std::vector<Item> items;
    for (auto& entry : entries) {
        const media::LinkKind kind = media::ClassifyLink(entry.url);
        if (kind == media::LinkKind::Unsupported || kind == media::LinkKind::Empty ||
            (kind == media::LinkKind::WebPage && online::ParseServiceLink(entry.url).service == online::Service::None)) continue;
        Item item;
        item.title = !entry.title.empty() ? std::move(entry.title) : !base.title.empty() ? base.title : media::LinkTitle(entry.url);
        item.url = std::move(entry.url);
        item.live = base.live;
        item.radio = base.radio;
        item.depth = base.depth + 1;
        items.push_back(std::move(item));
    }
    if (items.empty()) {
        ResetMedia(dlg, view);
        SetStatus(dlg, Tr(L"This playlist contains no playable link."));
        UpdateControls(dlg, view);
        return;
    }
    if (view.entries.empty()) {
        view.entries = std::move(items);
        view.entry = 0;
    } else {
        if (items.size() + view.entries.size() - 1 > kQueueLimit) {
            SetStatus(dlg, Tr(L"Playlist nesting or size limit reached."));
            return;
        }
        auto pos = view.entries.erase(view.entries.begin() + static_cast<ptrdiff_t>(view.entry));
        view.entries.insert(pos, std::make_move_iterator(items.begin()), std::make_move_iterator(items.end()));
    }
    OpenItem(dlg, view, view.entries[view.entry]);
}

void PlayParsedList(HWND dlg, PlayerView& view, media::Playlist list, const Item& item) {
    if (list.hls) {
        StartTrack(dlg, view, item); // HLS: Media Foundation reads the playlist itself
        return;
    }
    PlayEntries(dlg, view, std::move(list.entries), item);
}

void FetchPlaylist(HWND dlg, unsigned token, Item item) {
    auto result = std::make_unique<PlaylistResult>();
    result->token = token;
    result->item = std::move(item);
    net::HttpResult http;
    result->error = ReadMediaUrl(result->item.url, http, kWebPlaylistBytes, net::HttpRequest::MediaRead::Playlist);
    if (SUCCEEDED(result->error)) {
        result->item.url = std::move(http.finalUrl);
        result->playlist = media::ParsePlaylist(subtitles::DecodeText(http.body), result->item.url);
    }
    PostResult(dlg, WM_APP_PLAYLIST, std::move(result));
}

// An Internet Archive item page: its files make the playlist (online::ResolveArchive).
void FetchArchive(HWND dlg, unsigned token, Item item, std::wstring id) {
    auto result = std::make_unique<PlaylistResult>();
    result->token = token;
    result->item = std::move(item);
    std::wstring ignored;
    result->error = online::ResolveArchive(id, result->playlist, ignored);
    if (result->error == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) result->error = S_OK; // said as "no playable link"
    PostResult(dlg, WM_APP_PLAYLIST, std::move(result));
}

void OpenInBrowser(HWND dlg, const std::wstring& url) {
    if (!media::IsWebLink(url)) {
        Notice(dlg, Tr(L"Enter a link or choose a station."));
        return;
    }
    if (Launch(dlg, url))
        SetStatus(dlg, Tr(L"Video pages open in your browser; Maximus processes their sound and the karaoke follows them."));
}

// WebView2 events (UI thread): queued, then handled by WM_APP_WEB outside its callbacks.
void PushWeb(HWND dlg, unsigned generation, WebEvent event) {
    PlayerView* view = ViewOf(dlg);
    if (!view || view->closing || view->webGeneration != generation) return;
    if (view->webEvents.size() >= kWebEventLimit) view->webEvents.pop_front();
    view->webEvents.push_back(std::move(event));
    PostMessageW(dlg, WM_APP_WEB, generation, 0);
}

void PlayWeb(HWND dlg, PlayerView& view, const online::ServiceLink& link, Item item) {
    if (web::RuntimeVersion().empty()) {
        if (Launch(dlg, link.page.empty() ? item.url : link.page))
            SetStatus(dlg, Tr(L"WebView2 is missing: online services open in your browser."));
        return;
    }
    ResetMedia(dlg, view, true);
    if (!view.web) {
        try {
            view.web = std::make_unique<web::Player>();
        } catch (...) {
            SetStatus(dlg, TrFormat(L"Online player unavailable (0x%08lX).", static_cast<unsigned long>(E_OUTOFMEMORY)));
            return;
        }
    }
    if (item.title.empty()) item.title = online::ServiceName(link.service);
    view.current = std::move(item);
    view.webLink = link;
    const unsigned generation = view.webGeneration;
    web::Events events;
    events.state = [dlg, generation](const online::WebState& state) {
        WebEvent event;
        event.state = state;
        PushWeb(dlg, generation, std::move(event));
    };
    events.failed = [dlg, generation](HRESULT error) {
        WebEvent event;
        event.kind = WebEvent::Kind::Failed;
        event.error = error;
        PushWeb(dlg, generation, std::move(event));
    };
    events.fullScreen = [dlg, generation](bool full) {
        WebEvent event;
        event.kind = WebEvent::Kind::FullScreen;
        event.full = full;
        PushWeb(dlg, generation, std::move(event));
    };
    const HWND panel = Panel(dlg);
    if (!PlaceWebPlayer(dlg, view, link.service)) {
        SetStatus(dlg, Tr(L"The video window could not be opened."));
        UpdateOpaque(dlg, view);
        UpdateControls(dlg, view);
        return;
    }
    video::ShowPicture(panel);
    const HRESULT hr = view.web->Open(video::Surface(panel), link, view.volume, std::move(events));
    if (FAILED(hr)) {
        video::ShowText(panel, Tr(L"Videos and online players appear here."));
        SetStatus(dlg, TrFormat(L"Online player unavailable (0x%08lX).", static_cast<unsigned long>(hr)));
        UpdateOpaque(dlg, view);
        UpdateControls(dlg, view);
        return;
    }
    view.webActive = true;
    view.webStateAt = Clock::now();
    SetStatus(dlg, TrFormat(L"Connecting to %ls…", view.current.title.c_str()));
    SetTimer(dlg, kPlayerTimer, kPlayerTickMs, nullptr);
    UpdateOpaque(dlg, view);
    UpdateControls(dlg, view);
}

// Picks the backend by link kind (official player, playlist, Media Engine, browser); the caller sets the Context.
void OpenItem(HWND dlg, PlayerView& view, Item item) {
    ++view.playlistToken;
    const media::LinkKind kind = media::ClassifyLink(item.url);
    if (kind == media::LinkKind::Empty) {
        Notice(dlg, Tr(L"Enter a link or choose a station."));
        SetFocus(GetDlgItem(dlg, IDC_PLAYER_URL));
        return;
    }
    if (kind == media::LinkKind::Unsupported) {
        Notice(dlg, Tr(L"Unsupported link: use http, https or a file."));
        return;
    }
    const online::ServiceLink service = online::ParseServiceLink(item.url);
    if (service.service != online::Service::None) {
        PlayWeb(dlg, view, service, std::move(item));
        return;
    }
    if (std::wstring id = online::ArchiveIdentifier(item.url); !id.empty()) {
        if (item.depth >= 4) {
            SetStatus(dlg, Tr(L"Playlist nesting or size limit reached."));
            return;
        }
        ResetMedia(dlg, view);
        SetStatus(dlg, Tr(L"Reading the playlist…"));
        UpdateControls(dlg, view);
        if (!StartThread([dlg, token = view.playlistToken, item, id = std::move(id)] { FetchArchive(dlg, token, item, id); }))
            SetStatus(dlg, TrFormat(L"Playback error 0x%08lX.", static_cast<unsigned long>(E_OUTOFMEMORY)));
        return;
    }
    if (kind == media::LinkKind::WebPage) {
        OpenInBrowser(dlg, item.url);
        return;
    }
    if (kind != media::LinkKind::Playlist) {
        StartTrack(dlg, view, std::move(item));
        return;
    }
    if (item.depth >= 4) {
        SetStatus(dlg, Tr(L"Playlist nesting or size limit reached."));
        return;
    }
    if (media::IsWebLink(item.url)) {
        ResetMedia(dlg, view);
        SetStatus(dlg, Tr(L"Reading the playlist…"));
        UpdateControls(dlg, view);
        if (!StartThread([dlg, token = view.playlistToken, item] { FetchPlaylist(dlg, token, item); }))
            SetStatus(dlg, TrFormat(L"Playback error 0x%08lX.", static_cast<unsigned long>(E_OUTOFMEMORY)));
        return;
    }
    const std::wstring path = LocalPath(item.url);
    std::string bytes;
    const HRESULT hr = path.empty() ? E_INVALIDARG : ReadSmallFile(path, bytes, kFilePlaylistBytes);
    if (FAILED(hr)) {
        SetStatus(dlg, TrFormat(L"Playback error 0x%08lX.", static_cast<unsigned long>(hr)));
        return;
    }
    PlayParsedList(dlg, view, media::ParsePlaylist(subtitles::DecodeText(bytes), path), item);
}

void PlayItem(HWND dlg, PlayerView& view, Item item) {
    item.depth = 0;
    const auto kind = media::ClassifyLink(item.url);
    if (kind == media::LinkKind::Unsupported || kind == media::LinkKind::Empty) {
        OpenItem(dlg, view, std::move(item));
        return;
    }
    view.entries.clear();
    view.entry = 0;
    view.requested = item.url;
    SetText(dlg, IDC_PLAYER_URL, item.url);
    OpenItem(dlg, view, std::move(item));
}

void PlayLink(HWND dlg, PlayerView& view, std::wstring_view text) {
    Item item;
    item.radio = view.source == Source::Radio;
    item.url = media::NormalizeLink(text);
    SetText(dlg, IDC_PLAYER_URL, item.url);
    view.context = Context::None;
    PlayItem(dlg, view, std::move(item));
}

bool PlayEntry(HWND dlg, PlayerView& view, int direction) {
    if (view.entries.empty()) return false;
    const ptrdiff_t next = static_cast<ptrdiff_t>(view.entry) + direction;
    if (next < 0 || next >= static_cast<ptrdiff_t>(view.entries.size())) return false;
    view.entry = static_cast<size_t>(next);
    OpenItem(dlg, view, view.entries[view.entry]);
    return true;
}

bool PlayNeighbor(HWND dlg, PlayerView& view, int direction) {
    const std::vector<Item>* items = view.context == Context::Queue ? &view.queue
                                     : view.context == Context::List ? &view.list
                                                                     : nullptr;
    if (!items) return false;
    const ptrdiff_t next = view.index + direction;
    if (next < 0 || next >= static_cast<ptrdiff_t>(items->size())) return false;
    view.index = next;
    PlayItem(dlg, view, (*items)[static_cast<size_t>(next)]);
    return true;
}

bool AdvanceAfterEnd(HWND dlg, PlayerView& view) {
    if (PlayEntry(dlg, view, 1)) return true;
    if (view.context == Context::Queue || (view.context == Context::List && view.autoAdvance)) return PlayNeighbor(dlg, view, 1);
    return false;
}

void Skip(HWND dlg, PlayerView& view, int direction) {
    if (PlayEntry(dlg, view, direction) || PlayNeighbor(dlg, view, direction)) return;
    if (view.webActive && view.web) {
        view.web->Command(direction > 0 ? L"next" : L"previous");
        return;
    }
    Notice(dlg, direction > 0 ? Tr(L"Nothing after this item.") : Tr(L"Nothing before this item."));
}

std::wstring ErrorText(const PlayerView& view) {
    ComPtr<IMFMediaError> error;
    if (FAILED(view.engine->GetError(&error)) || !error)
        return TrFormat(L"Playback error 0x%08lX.", static_cast<unsigned long>(E_FAIL));
    const bool local = !LocalPath(view.current.url).empty();
    switch (error->GetErrorCode()) {
    case MF_MEDIA_ENGINE_ERR_NETWORK: return Tr(L"Network error: the stream cannot be reached.");
    case MF_MEDIA_ENGINE_ERR_SRC_NOT_SUPPORTED:
    case MF_MEDIA_ENGINE_ERR_DECODE:
        return local ? Tr(L"Windows cannot decode this file: a codec may be missing (Settings, Microsoft Store extensions).")
                     : Tr(L"Unsupported format or address. Web page opens the link in your browser.");
    default: {
        const HRESULT code = error->GetExtendedErrorCode();
        return TrFormat(L"Playback error 0x%08lX.", static_cast<unsigned long>(FAILED(code) ? code : E_FAIL));
    }
    }
}

// Sidecar subtitles next to a local video ("film.fr.srt", "film.srt"...), UI language first.
void LoadSidecar(HWND dlg, PlayerView& view) {
    const std::wstring path = LocalPath(view.current.url);
    if (path.empty()) return;
    PlaybackPreferences prefs;
    if (const LSTATUS status = ReadPlaybackPreferences(prefs)) {
        Notice(dlg, TrFormat(L"%ls: Windows error %ld.", Tr(L"Playback preferences"), status));
        return;
    }
    if (!prefs.sidecarSubtitles) return;
    const std::wstring language = UiLanguageCode();
    for (const auto& file : subtitles::FindSidecars(path, language)) {
        std::vector<subtitles::Cue> cues;
        if (!subtitles::LoadSubtitles(file, cues) || cues.empty()) continue;
        view.cues = std::move(cues);
        video::EnableSubtitles(Panel(dlg), true);
        return;
    }
}

void EngineEvent(HWND dlg, PlayerView& view, DWORD event) {
    if (!view.engine) return;
    switch (event) {
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA: {
        view.loaded = true;
        view.video = view.engine->HasVideo() != FALSE;
        if (!view.resumeUrl.empty()) { // a file reopened after its tags were saved
            if (view.resumeUrl == view.current.url) {
                if (view.resumeAt > 0.0) view.engine->SetCurrentTime(view.resumeAt);
                if (view.resumePaused) view.engine->Pause();
            }
            view.resumeUrl.clear();
        }
        if (view.video) {
            video::ShowPicture(Panel(dlg));
            FitVideo(dlg, view, true);
            LoadSidecar(dlg, view);
        } else video::ShowVisual(Panel(dlg), view.current.title); // radio, audio files: the visualizer replaces the picture
        UpdateOpaque(dlg, view);
        break;
    }
    case MF_MEDIA_ENGINE_EVENT_PLAYING:
        if (!view.casting) SetStatus(dlg, TrFormat(L"Playing: %ls", view.current.title.c_str()));
        break;
    // WAITING: playback stopped for lack of data. STALLED only says no data arrived for ~3 s, which happens between
    // the segments of a live HLS stream while it plays on: no status for it.
    case MF_MEDIA_ENGINE_EVENT_WAITING:
        if (!view.engine->IsPaused()) SetStatus(dlg, Tr(L"Buffering…"));
        break;
    case MF_MEDIA_ENGINE_EVENT_PAUSE:
        StopRecording(view);
        if (!view.casting && !view.engine->IsEnded()) SetStatus(dlg, Tr(L"Paused."));
        break;
    case MF_MEDIA_ENGINE_EVENT_ENDED:
        StopRecording(view);
        if (AdvanceAfterEnd(dlg, view)) return;
        SetStatus(dlg, Tr(L"Playback finished."));
        break;
    case MF_MEDIA_ENGINE_EVENT_ERROR: {
        if (!view.viaProxy && !view.webActive && view.current.live && !RunningPackaged() && proxy::Enabled() &&
            view.current.url.find_first_of(L"?#") == std::wstring::npos && media::IsWebLink(view.current.url)) {
            HRESULT relayError = S_OK;
            const std::wstring relayUrl = relay::Open(view.current.url, L"", &relayError);
            if (!relayUrl.empty()) {
                const Item original = view.current;
                StartTrack(dlg, view, original, relayUrl, true);
                return;
            }
        }
        const std::wstring text = ErrorText(view);
        ResetMedia(dlg, view);
        SetStatus(dlg, text);
        break;
    }
    case MF_MEDIA_ENGINE_EVENT_PLAY:
    case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE:
        break;
    default:
        return;
    }
    UpdateControls(dlg, view);
}

std::wstring WebErrorText(const PlayerView& view, const std::wstring& code) {
    const wchar_t* service = online::ServiceName(view.webLink.service);
    switch (view.webLink.service) {
    case online::Service::YouTube:
        if (code == L"youtube-100") return Tr(L"This video is unavailable or private.");
        if (code == L"youtube-101" || code == L"youtube-150")
            return Tr(L"The owner of this video does not allow playback in other applications: use Web page.");
        break;
    case online::Service::SoundCloud:
        return Tr(L"This track cannot be played here (removed, private or restricted).");
    default:
        break;
    }
    return TrFormat(L"%ls player error (%ls).", service, code.empty() ? L"?" : code.c_str());
}

void WebStateChanged(HWND dlg, PlayerView& view, const online::WebState& state) {
    view.webState = state;
    view.webStateAt = Clock::now();
    if (!state.title.empty() && (state.title != view.current.title || state.author != view.current.artist)) {
        view.current.title = state.title;
        view.current.artist = state.author;
    }
    if (state.state == L"ready") {
        view.webReady = true;
        if (view.webLink.content == online::Content::Clip)
            SetStatus(dlg, Tr(L"Check playback in the official clip player."));
    }
    else if (state.state == L"playing") SetStatus(dlg, TrFormat(L"Playing: %ls", view.current.title.c_str()));
    else if (state.state == L"paused") SetStatus(dlg, Tr(L"Paused."));
    else if (state.state == L"buffering") SetStatus(dlg, Tr(L"Buffering…"));
    else if (state.state == L"ended") {
        if (AdvanceAfterEnd(dlg, view)) return;
        SetStatus(dlg, Tr(L"Playback finished."));
    } else if (state.state == L"offline") SetStatus(dlg, Tr(L"This channel is offline."));
    else if (state.state == L"unconfirmed") SetStatus(dlg, Tr(L"No response from the player yet. Try Web page."));
    else if (state.state == L"error") SetStatus(dlg, WebErrorText(view, state.error));
    UpdateControls(dlg, view);
}

void WebEvents(HWND dlg, PlayerView& view) {
    while (!view.webEvents.empty() && !view.closing) {
        const unsigned generation = view.webGeneration;
        WebEvent event = std::move(view.webEvents.front());
        view.webEvents.pop_front();
        switch (event.kind) {
        case WebEvent::Kind::State:
            WebStateChanged(dlg, view, event.state);
            break;
        case WebEvent::Kind::Failed:
            ResetMedia(dlg, view);
            SetStatus(dlg, TrFormat(L"Online player unavailable (0x%08lX).", static_cast<unsigned long>(event.error)));
            UpdateControls(dlg, view);
            break;
        case WebEvent::Kind::FullScreen:
            video::SetFullScreen(Panel(dlg), event.full);
            break;
        }
        if (generation != view.webGeneration) break; // next item started: the remaining events are stale
    }
}

void ShowTime(HWND dlg, double position, double duration, bool live) {
    if (live) SetText(dlg, IDC_PLAYER_TIME, Tr(L"Live"));
    else if (duration > 0) SetText(dlg, IDC_PLAYER_TIME, media::FormatTime(position) + L" / " + media::FormatTime(duration));
    else SetText(dlg, IDC_PLAYER_TIME, media::FormatTime(position));
}

void Tick(HWND dlg, PlayerView& view) {
    if (!view.engine && !view.webActive) return;
    const Clock::time_point now = Clock::now();
    if (view.recording && view.recording->progress.done && !view.recording->progress.cancel.Cancelled()) {
        if (!view.recording->started) view.recording->started = now;
        const auto elapsed = std::chrono::duration<double>(now - *view.recording->started).count();
        SetStatus(dlg, TrFormat(L"Recording: %ls", media::FormatTime(elapsed).c_str()));
    }
    const bool playing = Playing(view);
    const double duration = CurrentDuration(view);
    double position = 0.0;
    bool live = false, seekable = false, known = false;
    if (view.engine) {
        live = EngineLive(view);
        position = std::max(0.0, view.engine->GetCurrentTime());
        seekable = duration > 0 && Seekable(*view.engine.Get());
        known = view.loaded;
        FitVideo(dlg, view, false);
    } else {
        live = WebLive(view);
        position = std::max(0.0, view.webState.position);
        if (playing) position += std::chrono::duration<double>(now - view.webStateAt).count();
        if (duration > 0) position = std::min(position, duration);
        seekable = duration > 0;
        known = !view.webState.state.empty() && view.webState.state != L"ready";
    }
    EnableWindow(GetDlgItem(dlg, IDC_PLAYER_POSITION), seekable);
    if (!view.seeking) {
        ShowTime(dlg, position, duration, live);
        const int at = duration > 0 ? static_cast<int>(std::lround(std::min(1.0, position / duration) * kPositionRange)) : 0;
        if (SliderPos(dlg, IDC_PLAYER_POSITION) != at) SendDlgItemMessageW(dlg, IDC_PLAYER_POSITION, TBM_SETPOS, TRUE, at);
    }
    if (!view.cues.empty()) {
        const std::wstring text = subtitles::TextAt(view.cues, position);
        if (video::Subtitle(Panel(dlg)) != text) video::SetSubtitle(Panel(dlg), text);
    }
    if (known) {
        const media::TrackTitle track = CurrentTrack(view);
        karaoke::ReportStream(live && view.engine && !view.video && media::IsWebLink(view.current.url) ? view.current.url : std::wstring());
        karaoke::ReportPlayback(track.title, track.artist, view.current.album, static_cast<int>(position * 1000.0),
                                live ? 0 : static_cast<int>(duration * 1000.0), playing);
    }
    UpdateControls(dlg, view);
}

void Seek(HWND dlg, PlayerView& view) {
    const double duration = CurrentDuration(view);
    if (duration <= 0) return;
    const double target = SliderPos(dlg, IDC_PLAYER_POSITION) * duration / kPositionRange;
    if (view.engine) view.engine->SetCurrentTime(target);
    else if (view.webActive && view.web) {
        view.web->Command(L"seek", target);
        view.webState.position = target;
        view.webStateAt = Clock::now();
    }
}

std::wstring Joined(std::initializer_list<std::wstring_view> parts) {
    std::wstring text;
    for (const auto part : parts) {
        if (part.empty()) continue;
        if (!text.empty()) text += L"  \u00B7  ";
        text += part;
    }
    return text;
}

// Markers of the Free-TV and iptv-org titles, spelled out.
std::wstring ChannelTags(const iptv::Channel& channel) {
    std::wstring tags;
    const auto add = [&tags](bool on, const wchar_t* english) {
        if (!on) return;
        if (!tags.empty()) tags += L", ";
        tags += Tr(english);
    };
    add(channel.geoBlocked, TrNoop(L"Geo-blocked"));
    add(channel.partTime, TrNoop(L"Not 24/7"));
    add(channel.sd, TrNoop(L"SD"));
    add(channel.youtube, L"YouTube");
    add(channel.dailymotion, L"Dailymotion");
    return tags;
}

// A file of the External media and This computer lists. The folder is shown whole when files from every drive are mixed.
Item FileRow(const std::filesystem::path& file, bool wholeFolder) {
    const std::wstring name = file.filename().wstring();
    const std::filesystem::path folder = wholeFolder ? file.parent_path() : file.parent_path().relative_path();
    return {.title = file.stem().wstring(), .url = file.wstring(), .label = Joined({name, folder.wstring()})};
}

void RefreshRows(HWND dlg, PlayerView& view) {
    const std::wstring filter = text::CleanQuery(Text(dlg, IDC_PLAYER_SEARCH));
    const auto keep = [&](std::wstring_view a, std::wstring_view b = {}) {
        return filter.empty() || text::Contains(a, filter) || (!b.empty() && text::Contains(b, filter));
    };
    std::vector<Item> rows;
    switch (view.source) {
    case Source::Radio:
        for (const auto& station : view.stations)
            rows.push_back({.title = station.name, .url = station.url, .label = media::StationLabel(station),
                            .uuid = station.uuid, .live = true, .radio = true});
        break;
    case Source::Tv: {
        // The group repeats the country in a country list: shown only when the list has several.
        const bool grouped = std::any_of(view.channels.begin(), view.channels.end(),
                                         [&](const media::Entry& channel) { return channel.group != view.channels.front().group; });
        for (const auto& channel : view.channels) {
            const iptv::Channel info = iptv::Describe(channel.title);
            const std::wstring name = info.name.empty() ? media::LinkTitle(channel.url) : info.name;
            if (!keep(name, channel.group)) continue;
            rows.push_back({.title = name, .url = channel.url,
                            .label = Joined({name, ChannelTags(info), grouped ? std::wstring_view(channel.group) : std::wstring_view()}),
                            .live = true});
        }
        break;
    }
    case Source::YouTube:
    case Source::SoundCloud:
    case Source::Twitch:
    case Source::Podcasts:
    case Source::Audius:
    case Source::Archive:
        for (const auto& result : view.found[ServiceIndex(view.source)])
            rows.push_back({.title = result.title, .url = result.url, .artist = result.author,
                            .label = Joined({result.title, result.author, result.detail}), .page = result.page,
                            .duration = result.duration, .live = result.live});
        break;
    case Source::Local:
        for (const auto& file : view.localFiles) {
            Item row = FileRow(file, true);
            if (keep(row.label)) rows.push_back(std::move(row));
        }
        break;
    case Source::External:
        for (const auto& file : view.files) {
            if (!keep(file.filename().wstring())) continue;
            rows.push_back(FileRow(file, false));
        }
        break;
    case Source::Network:
        if (view.netTrail.size() > 1 || view.netResults) rows.push_back({.title = L"..", .label = L"\u25C4 ..", .nav = Item::Nav::Up});
        for (const auto& entry : view.netResults ? view.netFound : view.netEntries) {
            if (entry.folder)
                rows.push_back({.title = entry.title, .label = L"\u25BA " + entry.title, .nav = Item::Nav::Open, .node = entry.node});
            else
                rows.push_back({.title = entry.title, .url = entry.url, .artist = entry.artist, .album = entry.album,
                                .label = Joined({entry.title, entry.artist, entry.album, entry.place}), .duration = entry.duration});
        }
        break;
    case Source::Queue:
        for (size_t i = 0; i < view.queue.size(); ++i) {
            const Item& queued = view.queue[i];
            if (!keep(queued.title, queued.artist)) continue;
            Item row = queued;
            const bool now = view.context == Context::Queue && view.index == static_cast<ptrdiff_t>(i);
            row.label = std::to_wstring(i + 1) + L". " + (now ? L"\u25B6 " : L"") + Joined({queued.title, queued.artist});
            row.origin = i;
            rows.push_back(std::move(row));
        }
        break;
    }
    const HWND list = GetDlgItem(dlg, IDC_PLAYER_STATIONS);
    const int selected = static_cast<int>(SendMessageW(list, LB_GETCURSEL, 0, 0));
    const bool same = rows.size() == view.rows.size();
    view.rows = std::move(rows);
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    SendMessageW(list, LB_INITSTORAGE, view.rows.size(), view.rows.size() * 48 * sizeof(wchar_t));
    for (const auto& row : view.rows) SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(row.label.c_str()));
    if (!view.hint.empty() && (view.source == Source::Network || (view.rows.empty() && IsService(view.source))))
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(view.hint.c_str()));
    if (same && selected >= 0 && selected < static_cast<int>(view.rows.size())) SendMessageW(list, LB_SETCURSEL, selected, 0);
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, nullptr, TRUE);
    UpdateControls(dlg, view);
}

const Item* SelectedRow(HWND dlg, const PlayerView& view) {
    const auto index = static_cast<int>(SendDlgItemMessageW(dlg, IDC_PLAYER_STATIONS, LB_GETCURSEL, 0, 0));
    return index >= 0 && static_cast<size_t>(index) < view.rows.size() ? &view.rows[static_cast<size_t>(index)] : nullptr;
}

// Radio Browser counts station plays (its "Popular" ranking): one anonymous call per play.
void CountClick(const PlayerView& view, const Item& item) {
    if (item.uuid.empty() || view.server.empty()) return;
    StartThread([url = L"https://" + view.server + L"/json/url/" + net::UrlEncode(item.uuid)] {
        net::HttpResult ignored;
        net::HttpGet(url, ignored, 64u << 10);
    });
}

void OpenNetworkRow(HWND dlg, PlayerView& view, const Item& row);

bool PlaySelected(HWND dlg, PlayerView& view) {
    const Item* row = SelectedRow(dlg, view);
    if (!row) return false;
    if (view.source == Source::Queue) {
        if (row->origin >= view.queue.size()) return false;
        view.context = Context::Queue;
        view.index = static_cast<ptrdiff_t>(row->origin);
        PlayItem(dlg, view, view.queue[row->origin]);
        RefreshRows(dlg, view);
        return true;
    }
    const Item item = *row;
    if (item.nav != Item::Nav::None) {
        OpenNetworkRow(dlg, view, item);
        return true;
    }
    view.list = view.rows;
    view.index = SendDlgItemMessageW(dlg, IDC_PLAYER_STATIONS, LB_GETCURSEL, 0, 0);
    if (view.source == Source::Network) { // folders are not tracks: the next track is the next file
        const auto folders = [](const Item& other) { return other.nav != Item::Nav::None; };
        view.index -= std::count_if(view.list.begin(), view.list.begin() + view.index, folders);
        std::erase_if(view.list, folders);
    }
    view.context = Context::List;
    view.autoAdvance = view.source == Source::Local || view.source == Source::External || view.source == Source::Network;
    if (view.source == Source::Radio) CountClick(view, item);
    PlayItem(dlg, view, item);
    return true;
}

void ShowFavorites(HWND dlg, PlayerView& view, bool announce) {
    view.favorites = true;
    ++view.searchToken; // a search in flight no longer replaces the list
    const std::wstring filter = text::CleanQuery(Text(dlg, IDC_PLAYER_SEARCH));
    std::vector<media::Station> favorites = ReadFavorites();
    const bool none = favorites.empty();
    std::erase_if(favorites, [&](const media::Station& s) {
        const auto kind = media::ClassifyLink(s.url);
        return kind == media::LinkKind::Empty || kind == media::LinkKind::Unsupported ||
               (!filter.empty() && !text::Contains(s.name, filter));
    });
    view.stations = std::move(favorites);
    RefreshRows(dlg, view);
    if (!announce) return;
    if (none) Notice(dlg, Tr(L"No favorites yet: pick a station, then click Favorite."));
    else if (view.stations.empty()) Notice(dlg, Tr(L"No station found."));
    else Notice(dlg, TrFormat(L"%d stations found.", static_cast<int>(view.stations.size())));
}

void FetchStations(HWND dlg, unsigned token, std::wstring preferred, std::wstring path) {
    auto result = std::make_unique<StationsResult>();
    result->token = token;
    result->error = HRESULT_FROM_WIN32(ERROR_HOST_UNREACHABLE);
    const auto attempt = [&](const std::wstring& server) {
        net::HttpResult http;
        HRESULT hr = net::HttpGet(L"https://" + server + path, http);
        if (SUCCEEDED(hr) && http.status != 200) hr = HttpError(http.status);
        net::JsonValue json;
        if (SUCCEEDED(hr) && !net::ParseJson(http.body, json)) hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        result->error = hr;
        if (FAILED(hr)) return false;
        result->stations = media::ParseStations(json, kStationLimit);
        result->server = server;
        return true;
    };
    bool done = !preferred.empty() && attempt(preferred);
    if (!done) {
        int tries = 0;
        for (const auto& server : media::RadioBrowserServers()) {
            if (server == preferred) continue;
            if ((done = attempt(server)) || ++tries == 3) break;
        }
    }
    PostResult(dlg, WM_APP_STATIONS, std::move(result));
}

void FindStations(HWND dlg, PlayerView& view) {
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    const Genre& genre = kGenres[index >= 0 && index < static_cast<int>(std::size(kGenres)) ? index : 0];
    if (!genre.key) {
        ShowFavorites(dlg, view, true);
        return;
    }
    view.favorites = false;
    const unsigned token = ++view.searchToken;
    std::wstring path = media::StationsPath(genre.key, genre.value, text::CleanQuery(Text(dlg, IDC_PLAYER_SEARCH)), kStationLimit);
    Notice(dlg, Tr(L"Searching stations…"));
    UpdateControls(dlg, view);
    if (!StartThread([dlg, token, server = view.server, path = std::move(path)] { FetchStations(dlg, token, server, path); }))
        Notice(dlg, TrFormat(L"Station directory unavailable (0x%08lX).", static_cast<unsigned long>(E_OUTOFMEMORY)));
}

void AddFavorite(HWND dlg, PlayerView& view) {
    if (view.update && view.update->favorites) {
        Notice(dlg, Tr(L"The favorites are being updated: wait or stop the update."));
        return;
    }
    media::Station station;
    const std::wstring link = media::NormalizeLink(Text(dlg, IDC_PLAYER_URL));
    if (const Item* row = SelectedRow(dlg, view); row && (link.empty() || row->url == link))
        station = {.name = row->title, .url = row->url, .uuid = row->uuid};
    else if ((view.engine || view.webActive) && !view.current.url.empty() && (link.empty() || link == view.current.url))
        station = {.name = view.current.title, .url = view.current.url};
    else station = {.name = media::LinkTitle(link), .url = link};
    const auto kind = media::ClassifyLink(station.url);
    if (kind == media::LinkKind::Empty || kind == media::LinkKind::Unsupported) {
        Notice(dlg, Tr(L"Invalid or unsupported link."));
        return;
    }
    if (station.name.empty()) station.name = media::LinkTitle(station.url);
    std::vector<media::Station> favorites = ReadFavorites();
    if (std::any_of(favorites.begin(), favorites.end(), [&](const media::Station& s) { return s.url == station.url; })) {
        Notice(dlg, Tr(L"Already in favorites."));
        return;
    }
    favorites.push_back(station);
    if (const LSTATUS status = WriteFavorites(favorites)) {
        Report(dlg, Tr(L"Favorite"), status);
        return;
    }
    if (view.favorites) ShowFavorites(dlg, view, false);
    Notice(dlg, TrFormat(L"“%ls” added to favorites.", station.name.c_str()));
}

void RemoveFavorite(HWND dlg, PlayerView& view) {
    if (view.update && view.update->favorites) {
        Notice(dlg, Tr(L"The favorites are being updated: wait or stop the update."));
        return;
    }
    const Item* selected = view.favorites ? SelectedRow(dlg, view) : nullptr;
    if (!selected) return;
    const Item station = *selected;
    std::vector<media::Station> favorites = ReadFavorites();
    std::erase_if(favorites, [&](const media::Station& s) { return s.url == station.url; });
    if (const LSTATUS status = WriteFavorites(favorites)) {
        Report(dlg, Tr(L"Remove"), status);
        return;
    }
    ShowFavorites(dlg, view, false);
    Notice(dlg, TrFormat(L"“%ls” removed from favorites.", station.title.c_str()));
}

std::wstring QueryText(HWND dlg) {
    std::wstring query;
    online::ClassifyTyped(Text(dlg, IDC_PLAYER_SEARCH), query);
    return query;
}

online::TwitchKind SearchKind(HWND dlg, const PlayerView& view) {
    if (view.source != Source::Twitch) return online::TwitchKind::Channels;
    return static_cast<online::TwitchKind>(std::clamp(Selected(dlg, IDC_PLAYER_GENRE), 0, 2));
}

// Search without a key allowed (Settings): the sites' own pages are read and the list can follow the typing.
bool KeylessAllowed() {
    PlaybackPreferences prefs;
    return ReadPlaybackPreferences(prefs) == ERROR_SUCCESS && prefs.keylessSearch;
}

// With no text the list shows what is popular: SoundCloud and Audius trending tracks, Twitch live channels. YouTube, the
// Twitch clips and videos, Podcasts and the Internet Archive need a query.
bool CanBrowse(HWND dlg, const PlayerView& view) {
    if (view.source == Source::Audius) return true; // official open API: no key, no setting
    return KeylessAllowed() && (view.source == Source::SoundCloud ||
                                (view.source == Source::Twitch && SearchKind(dlg, view) == online::TwitchKind::Channels));
}

// The list says why it is empty: the status line cannot be read from the list.
void ShowListMessage(HWND dlg, PlayerView& view, const std::wstring& text) {
    view.found[ServiceIndex(view.source)].clear();
    view.hint = text;
    RefreshRows(dlg, view);
}

void ShowIdleList(HWND dlg, PlayerView& view) {
    ++view.searchToken; // a search in flight no longer replaces the list
    ShowListMessage(dlg, view, Tr(L"Enter something to search."));
}

// Searches the text of the field, or browses if it is empty. The list keeps its results until the answer comes, unless
// it has none: it then says that it is waiting.
void StartSearch(HWND dlg, PlayerView& view, const std::wstring& query) {
    PlaybackPreferences prefs;
    if (const LSTATUS status = ReadPlaybackPreferences(prefs)) {
        Notice(dlg, TrFormat(L"%ls: Windows error %ld.", Tr(L"Playback preferences"), status));
        return;
    }
    const Source source = view.source;
    const online::Service service = ServiceOf(source);
    const online::TwitchKind kind = SearchKind(dlg, view);
    const bool keyless = prefs.keylessSearch;
    const unsigned token = ++view.searchToken;
    const std::wstring waiting = TrFormat(L"Searching %ls…", SourceName(source));
    Notice(dlg, waiting);
    if (view.found[ServiceIndex(source)].empty()) ShowListMessage(dlg, view, waiting);
    const bool started = StartThread([dlg, token, source, service, kind, query, keyless] {
        auto reply = std::make_unique<SearchReply>();
        reply->token = token;
        reply->source = source;
        reply->query = query;
        reply->error = online::Search(service, kind, query, keyless, reply->results, reply->message);
        PostResult(dlg, WM_APP_SEARCH, std::move(reply));
    });
    if (!started) {
        const std::wstring text = TrFormat(L"%ls search failed: %ls", SourceName(source), HexCode(E_OUTOFMEMORY).c_str());
        Notice(dlg, text);
        ShowListMessage(dlg, view, text);
    }
}

// Enter, the Search button or a change of type.
void SearchService(HWND dlg, PlayerView& view) {
    KillTimer(dlg, kSearchTimer);
    const std::wstring query = QueryText(dlg);
    if (query.empty() && !CanBrowse(dlg, view)) {
        Notice(dlg, Tr(L"Enter something to search."));
        SetFocus(GetDlgItem(dlg, IDC_PLAYER_SEARCH));
        return;
    }
    StartSearch(dlg, view, query);
}

// The text has rested for online::kTypedDelayMs: search as you type, within the limits that protect the services.
void TypedSearch(HWND dlg, PlayerView& view) {
    std::wstring query;
    const online::TypedAction action = online::ClassifyTyped(Text(dlg, IDC_PLAYER_SEARCH), query);
    if (!IsService(view.source) || action == online::TypedAction::Wait) return;
    // The open catalogs answer through their official APIs: no setting needed. The sites' own endpoints need it.
    if (action == online::TypedAction::Browse ? !CanBrowse(dlg, view) : !IsCatalog(view.source) && !KeylessAllowed()) return;
    // The quota of a YouTube key is limited and a search takes a hundredth of it: only Enter spends it.
    if (view.source == Source::YouTube && !online::ReadSecret(online::kYouTubeKey).empty()) return;
    StartSearch(dlg, view, query);
}

void SearchDone(HWND dlg, PlayerView& view, SearchReply& reply) {
    if (view.source != reply.source) return;
    const wchar_t* name = SourceName(reply.source);
    std::wstring failure;
    if (reply.error == S_FALSE) // no key, and search without a key is disabled (Settings)
        failure = RunningPackaged() ? TrFormat(L"No %ls key. Add one in Settings.", name)
                                    : TrFormat(L"No %ls key. Add one in Settings or allow search without a key.", name);
    else if (FAILED(reply.error) && reply.message.empty() && online::IsConnectionFailure(reply.error))
        failure = TrFormat(L"Cannot reach %ls: check your Internet connection.", name);
    else if (FAILED(reply.error))
        failure = TrFormat(L"%ls search failed: %ls", name, reply.message.empty() ? HexCode(reply.error).c_str() : reply.message.c_str());
    else if (reply.results.empty())
        failure = Tr(L"No result.");
    if (!failure.empty()) {
        Notice(dlg, failure);
        ShowListMessage(dlg, view, failure);
        return;
    }
    const int count = static_cast<int>(reply.results.size());
    view.found[ServiceIndex(reply.source)] = std::move(reply.results);
    view.hint.clear();
    RefreshRows(dlg, view);
    Notice(dlg, TrFormat(L"%d results.", count));
}

void OpenWebsite(HWND dlg, const PlayerView& view) {
    if (const Item* row = SelectedRow(dlg, view)) Launch(dlg, row->page.empty() ? row->url : row->page);
    else Launch(dlg, online::SearchPageUrl(ServiceOf(view.source), text::CleanQuery(Text(dlg, IDC_PLAYER_SEARCH))));
}

// User lists keep their registry indices, followed by All countries, topics and the localized, sorted countries.
std::vector<TvList> BuildTvLists() {
    std::vector<TvList> lists;
    for (auto& [name, link] : ReadIptv()) lists.push_back({.name = std::move(name), .link = std::move(link)});
    lists.push_back({.name = Tr(L"All countries"), .link = iptv::ListUrl({}), .builtin = true});
    for (const auto& topic : iptv::Topics())
        lists.push_back({.name = Tr(topic.name), .link = iptv::ListUrl(topic.slug), .slug = topic.slug, .builtin = true});
    const auto countries = static_cast<std::ptrdiff_t>(lists.size());
    for (const auto& country : iptv::Countries())
        lists.push_back({.name = Tr(country.name), .link = iptv::ListUrl(country.slug), .slug = country.slug, .builtin = true});
    const std::wstring locale = UiLocaleName();
    std::sort(lists.begin() + countries, lists.end(), [&locale](const TvList& a, const TvList& b) {
        const int order = CompareStringEx(locale.c_str(), LINGUISTIC_IGNORECASE, a.name.c_str(), -1, b.name.c_str(), -1, nullptr, nullptr, 0);
        return order ? order == CSTR_LESS_THAN : _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    return lists;
}

bool BuiltinListSelected(HWND dlg, const PlayerView& view) {
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    return index >= 0 && static_cast<size_t>(index) < view.tvLists.size() && view.tvLists[static_cast<size_t>(index)].builtin;
}

// The copy an update leaves: named after the slug of a Free-TV list, after the address of a list of the user.
std::wstring CheckedListName(const TvList& list) { return list.builtin ? list.slug : iptv::CheckedName(list.link); }

void ShowUpdateButton(HWND dlg, const PlayerView& view) {
    if (view.update) SetButton(dlg, IDC_PLAYER_UPDATE, Tr(L"Stop"), L'\uE71A');
    else SetButton(dlg, IDC_PLAYER_UPDATE, Tr(L"Update list"), L'\uE72C');
}

// The thread finishes the link it is testing, then returns without writing anything.
void StopUpdate(HWND dlg, PlayerView& view) {
    if (!view.update) return;
    view.update->progress.cancel = true;
    view.update.reset();
    ++view.updateToken;
    ShowUpdateButton(dlg, view);
}

// The list shown last, else the list of the user's country, else every country.
int DefaultTvList(PlayerView& view) {
    view.tvChoice = ReadListChoice();
    const iptv::Country* home = iptv::HomeCountry();
    int country = -1, all = 0;
    for (size_t i = 0; i < view.tvLists.size(); ++i) {
        const TvList& list = view.tvLists[i];
        if (!view.tvChoice.empty() && TvKey(list) == view.tvChoice) return static_cast<int>(i);
        if (list.builtin && list.slug.empty()) all = static_cast<int>(i);
        if (home && list.builtin && list.slug == home->slug) country = static_cast<int>(i);
    }
    return country >= 0 ? country : all;
}

// Written only when the user picks another list: opening the studio must not create a registry value.
void SaveListChoice(HWND dlg, PlayerView& view) {
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    if (index < 0 || static_cast<size_t>(index) >= view.tvLists.size()) return;
    const std::wstring key = TvKey(view.tvLists[static_cast<size_t>(index)]);
    if (key != view.tvChoice && WriteListChoice(key) == ERROR_SUCCESS) view.tvChoice = key;
}

// select < 0: the default list.
void FillIptvCombo(HWND dlg, PlayerView& view, int select) {
    view.tvLists = BuildTvLists();
    const HWND combo = GetDlgItem(dlg, IDC_PLAYER_GENRE);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    for (const auto& list : view.tvLists) AddItem(dlg, IDC_PLAYER_GENRE, list.name.c_str());
    if (select < 0) select = DefaultTvList(view);
    SendMessageW(combo, CB_SETCURSEL, std::clamp(select, 0, static_cast<int>(view.tvLists.size()) - 1), 0);
    UpdateControls(dlg, view);
}

std::wstring ShortDate(const FILETIME& time) {
    SYSTEMTIME utc{}, local{};
    wchar_t text[64]{};
    if (!FileTimeToSystemTime(&time, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local) ||
        !GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &local, nullptr, text, static_cast<int>(std::size(text)), nullptr))
        return {};
    return text;
}

void FetchChannels(HWND dlg, PlayerView& view, TvList list, bool adding) {
    const unsigned token = ++view.channelToken;
    Notice(dlg, Tr(L"Reading the playlist…"));
    const std::wstring checkedName = CheckedListName(list);
    const bool started = StartThread([dlg, token, list = std::move(list), adding, checkedName] {
        auto result = std::make_unique<ChannelsResult>();
        result->token = token;
        result->name = list.name;
        result->link = list.link;
        result->adding = adding;
        // The last update answers without the network: only channels that were tested.
        if (std::string tested; !adding && iptv::ReadChecked(checkedName, tested, &result->tested)) {
            result->playlist = media::ParsePlaylist(subtitles::DecodeText(tested), list.link, media::kChannelEntries);
            if (!result->playlist.entries.empty()) {
                result->checked = true;
                result->base = list.link;
                PostResult(dlg, WM_APP_CHANNELS, std::move(result));
                return;
            }
            result->playlist = {};
        }
        std::string bytes;
        if (media::IsWebLink(list.link)) {
            net::HttpResult http;
            result->error = ReadMediaUrl(list.link, http, kChannelListBytes, net::HttpRequest::MediaRead::Playlist);
            result->base = std::move(http.finalUrl);
            bytes = std::move(http.body);
        } else {
            result->base = LocalPath(list.link);
            result->error = result->base.empty() ? E_INVALIDARG : ReadSmallFile(result->base, bytes, kChannelListBytes);
        }
        if (SUCCEEDED(result->error))
            result->playlist = media::ParsePlaylist(subtitles::DecodeText(bytes), result->base, media::kChannelEntries);
        if (list.builtin) {
            if (SUCCEEDED(result->error) && (result->playlist.hls || !result->playlist.entries.empty())) iptv::WriteCache(list.slug, bytes);
            else if (std::string saved; iptv::ReadCache(list.slug, saved)) {
                media::Playlist copy = media::ParsePlaylist(subtitles::DecodeText(saved), list.link, media::kChannelEntries);
                if (copy.hls || !copy.entries.empty()) {
                    result->error = S_OK;
                    result->base = list.link;
                    result->playlist = std::move(copy);
                    result->cached = true;
                }
            }
        }
        PostResult(dlg, WM_APP_CHANNELS, std::move(result));
    });
    if (!started) Notice(dlg, TrFormat(L"Playlist unavailable (0x%08lX).", static_cast<unsigned long>(E_OUTOFMEMORY)));
}

void LoadChannels(HWND dlg, PlayerView& view) {
    view.channels.clear();
    RefreshRows(dlg, view);
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    if (index < 0 || static_cast<size_t>(index) >= view.tvLists.size()) { ++view.channelToken; return; }
    FetchChannels(dlg, view, view.tvLists[static_cast<size_t>(index)], false);
}

void ChannelsDone(HWND dlg, PlayerView& view, ChannelsResult& result) {
    if (FAILED(result.error)) {
        Notice(dlg, PlaylistError(result.error));
        return;
    }
    if (!result.playlist.hls && result.playlist.entries.empty()) {
        Notice(dlg, Tr(L"This playlist contains no playable link."));
        return;
    }
    if (result.adding) {
        auto lists = ReadIptv();
        const auto found = std::find_if(lists.begin(), lists.end(), [&](const auto& list) { return list.second == result.link; });
        const int select = static_cast<int>(found - lists.begin());
        if (found == lists.end()) {
            lists.emplace_back(result.name, result.link); // keep the original address, not a temporary or signed redirect
            if (const LSTATUS status = WriteIptv(lists)) { Report(dlg, Tr(L"Add list"), status); return; }
        }
        FillIptvCombo(dlg, view, select);
        SaveListChoice(dlg, view);
    }
    if (result.playlist.hls) view.channels.assign(1, media::Entry{.title = result.name, .url = result.base});
    else view.channels = std::move(result.playlist.entries);
    RefreshRows(dlg, view);
    const int count = static_cast<int>(view.channels.size());
    if (result.checked) Notice(dlg, TrFormat(L"%d channels, tested on %ls.", count, ShortDate(result.tested).c_str()));
    else if (result.cached) Notice(dlg, TrFormat(L"%d channels (saved copy: the list could not be updated).", count));
    else if (result.playlist.rejected)
        Notice(dlg, TrFormat(L"%d channels; %d invalid links skipped.", count, static_cast<int>(result.playlist.rejected)));
    else Notice(dlg, TrFormat(L"%d channels.", count));
}

// Called from the test threads: one progress message every kProgressMs at most.
std::function<void()> ProgressNotifier(HWND dlg, unsigned token, UpdateJob* state) {
    return [dlg, token, state] {
        const ULONGLONG now = GetTickCount64();
        ULONGLONG last = state->shown.load();
        if (now - last >= kProgressMs && state->shown.compare_exchange_strong(last, now))
            PostMessageW(dlg, WM_APP_IPTV_PROGRESS, token, 0);
    };
}

void UpdateRadio(HWND dlg, PlayerView& view);

// Downloads the sources of the list shown (for a Free-TV list, its iptv-org counterpart too), tests every link and keeps
// once each channel that answered; a second click stops it. The list shown changes only if some channel answered.
// In the Radio source the same button tests the stations (UpdateRadio).
void UpdateList(HWND dlg, PlayerView& view) {
    if (view.update) {
        StopUpdate(dlg, view);
        Notice(dlg, Tr(L"Update stopped."));
        return;
    }
    if (view.source == Source::Radio) {
        UpdateRadio(dlg, view);
        return;
    }
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    if (index < 0 || static_cast<size_t>(index) >= view.tvLists.size()) return;
    const TvList list = view.tvLists[static_cast<size_t>(index)];
    std::vector<iptv::Source> sources = list.builtin ? iptv::Sources(list.slug) : std::vector<iptv::Source>{{.url = list.link}};
    const bool groupNames = !list.builtin || list.slug.empty(); // the same name in two countries is two channels
    const std::wstring checkedName = CheckedListName(list);
    auto job = std::make_shared<UpdateJob>();
    const unsigned token = ++view.updateToken;
    ++view.channelToken; // a list still being read would overwrite the result
    view.update = job;
    ShowUpdateButton(dlg, view);
    Notice(dlg, Tr(L"Downloading the lists…"));
    const bool started = StartThread([dlg, token, job, sources = std::move(sources), groupNames, checkedName] {
        auto reply = std::make_unique<ListUpdate>();
        reply->token = token;
        reply->result = iptv::Update(sources, groupNames, job->progress, ProgressNotifier(dlg, token, job.get()));
        if (!reply->result.cancelled && !reply->result.channels.empty() && !job->progress.cancel)
            iptv::WriteChecked(checkedName, net::WideToUtf8(media::WritePlaylist(reply->result.channels)));
        PostResult(dlg, WM_APP_IPTV_UPDATE, std::move(reply));
    });
    if (started) return;
    view.update.reset();
    ShowUpdateButton(dlg, view);
    Notice(dlg, TrFormat(L"Playlist unavailable (0x%08lX).", static_cast<unsigned long>(E_OUTOFMEMORY)));
}

void UpdateProgressed(HWND dlg, const PlayerView& view) {
    const iptv::UpdateProgress& progress = view.update->progress;
    const size_t total = progress.total;
    if (!total) Notice(dlg, view.source == Source::Radio ? Tr(L"Searching stations…") : Tr(L"Downloading the lists…"));
    else Notice(dlg, TrFormat(L"Testing streams: %d of %d…", static_cast<int>(progress.done.load()), static_cast<int>(total)));
}

void UpdateDone(HWND dlg, PlayerView& view, ListUpdate& reply) {
    view.update.reset();
    ShowUpdateButton(dlg, view);
    iptv::UpdateResult& result = reply.result;
    if (result.cancelled) return;
    if (!result.sources) {
        Notice(dlg, PlaylistError(FAILED(result.error) ? result.error : E_FAIL));
        return;
    }
    if (result.channels.empty()) {
        Notice(dlg, Tr(L"No channel answered: the list was kept."));
        return;
    }
    view.channels = std::move(result.channels);
    RefreshRows(dlg, view);
    Notice(dlg, TrFormat(L"%d channels work; %d dead links and %d duplicates removed.", static_cast<int>(view.channels.size()),
                         static_cast<int>(result.dead), static_cast<int>(result.duplicates)));
}

// The favorites are tested and refreshed (a station that moved gets its new link, the ones that answer nowhere are
// offered for removal); any other list of the Radio source is searched again, wider, and tested: only the stations that
// answer from this computer remain. The same button, the same progress and the same Stop as the TV lists.
void UpdateRadio(HWND dlg, PlayerView& view) {
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    const Genre& genre = kGenres[index >= 0 && index < static_cast<int>(std::size(kGenres)) ? index : 0];
    std::vector<media::Station> saved;
    std::wstring path;
    if (!genre.key) {
        saved = ReadFavorites();
        if (saved.empty()) {
            Notice(dlg, Tr(L"No favorites yet: pick a station, then click Favorite."));
            return;
        }
    } else {
        path = media::StationsPath(genre.key, genre.value, text::CleanQuery(Text(dlg, IDC_PLAYER_SEARCH)), kUpdateStations);
    }
    auto job = std::make_shared<UpdateJob>();
    job->favorites = path.empty();
    const unsigned token = ++view.updateToken;
    ++view.searchToken; // a search in flight no longer replaces the list
    view.update = job;
    ShowUpdateButton(dlg, view);
    Notice(dlg, Tr(L"Searching stations…"));
    const bool started = StartThread([dlg, token, job, saved = std::move(saved), path = std::move(path), server = view.server] {
        auto reply = std::make_unique<RadioUpdate>();
        reply->token = token;
        reply->favorites = path.empty();
        radio::Directory directory({}, server);
        const std::function<void()> changed = ProgressNotifier(dlg, token, job.get());
        if (reply->favorites) reply->result = radio::Refresh(saved, directory, job->progress, changed);
        else reply->result = radio::Search(path, static_cast<size_t>(kUpdateStations), directory, job->progress, changed);
        PostResult(dlg, WM_APP_RADIO_UPDATE, std::move(reply));
    });
    if (started) return;
    view.update.reset();
    ShowUpdateButton(dlg, view);
    Notice(dlg, TrFormat(L"Station directory unavailable (0x%08lX).", static_cast<unsigned long>(E_OUTOFMEMORY)));
}

void RadioUpdateDone(HWND dlg, PlayerView& view, RadioUpdate& reply) {
    view.update.reset();
    ShowUpdateButton(dlg, view);
    radio::Result& result = reply.result;
    if (result.cancelled) return;
    if (!result.server.empty()) view.server = result.server;
    if (!reply.favorites) {
        if (FAILED(result.error)) {
            Notice(dlg, TrFormat(L"Station directory unavailable (0x%08lX).", static_cast<unsigned long>(result.error)));
            return;
        }
        view.stations = std::move(result.stations);
        RefreshRows(dlg, view);
        if (view.stations.empty()) Notice(dlg, Tr(L"No station found."));
        else Notice(dlg, TrFormat(L"%d stations work; %d dead links and %d duplicates removed.", static_cast<int>(view.stations.size()),
                                  static_cast<int>(result.dead), static_cast<int>(result.duplicates)));
        return;
    }

    // Nothing is removed from the favorites without asking, and nothing if the directory could not be asked: a station
    // is only lost when the directory had no other link for it.
    const int working = static_cast<int>(result.stations.size() - result.lost.size());
    std::vector<media::Station> keep = std::move(result.stations);
    bool remove = false;
    if (!result.lost.empty() && SUCCEEDED(result.error)) {
        std::wstring names;
        for (size_t i = 0; i < result.lost.size() && i < 8; ++i) names += L"\n\u2022 " + result.lost[i].name;
        if (result.lost.size() > 8) names += L"\n\u2026";
        const std::wstring question = TrFormat(L"%d favorites no longer answer, and the directory has no other link for them.",
                                               static_cast<int>(result.lost.size())) + L"\n" + names + L"\n\n" + Tr(L"Remove them from your favorites?");
        remove = ShowBox(dlg, question, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
    }
    if (remove)
        std::erase_if(keep, [&](const media::Station& station) {
            return std::any_of(result.lost.begin(), result.lost.end(),
                               [&](const media::Station& gone) { return gone.url == station.url && gone.name == station.name; });
        });
    if (result.replaced || result.duplicates || remove) {
        if (const LSTATUS status = WriteFavorites(keep)) {
            Report(dlg, Tr(L"Favorite"), status);
            return;
        }
    }
    ShowFavorites(dlg, view, false);
    if (FAILED(result.error)) Notice(dlg, TrFormat(L"Station directory unavailable (0x%08lX).", static_cast<unsigned long>(result.error)));
    else if (!result.replaced && !result.duplicates && !remove && result.lost.empty()) Notice(dlg, TrFormat(L"All %d favorites work.", working));
    else Notice(dlg, TrFormat(L"%d favorites work; %d links replaced, %d removed.", working, static_cast<int>(result.replaced),
                              static_cast<int>(result.duplicates + (remove ? result.lost.size() : 0))));
}

std::wstring PickFile(HWND dlg, const COMDLG_FILTERSPEC* types, UINT count) {
    ComPtr<IFileOpenDialog> picker;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) return {};
    picker->SetFileTypes(count, types);
    DWORD options = 0;
    if (SUCCEEDED(picker->GetOptions(&options))) picker->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
    ComPtr<IShellItem> item;
    if (FAILED(picker->Show(GetAncestor(dlg, GA_ROOT))) || FAILED(picker->GetResult(&item))) return {};
    PWSTR path = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) return {};
    std::wstring file = path;
    CoTaskMemFree(path);
    return file;
}

// Uses the Link field unless it only echoes the item now playing; otherwise asks for a playlist file.
void AddIptvList(HWND dlg, PlayerView& view) {
    std::wstring link = media::NormalizeLink(Text(dlg, IDC_PLAYER_URL));
    if (link.empty() || (!view.current.url.empty() && (link == view.current.url || LocalPath(link) == view.current.url))) {
        const std::wstring playlists = formats::PlaylistPatterns();
        const COMDLG_FILTERSPEC types[] = {{Tr(L"Playlists"), playlists.c_str()}, {Tr(L"All files"), L"*.*"}};
        link = PickFile(dlg, types, static_cast<UINT>(std::size(types)));
        if (link.empty()) return;
    }
    if (!media::IsWebLink(link) && LocalPath(link).empty()) {
        Notice(dlg, Tr(L"Invalid or unsupported link."));
        return;
    }
    std::wstring name = media::LinkTitle(link);
    if (name.empty()) name = media::LinkHost(link);
    FetchChannels(dlg, view, TvList{.name = std::move(name), .link = std::move(link)}, true);
}

void RemoveIptvList(HWND dlg, PlayerView& view) {
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    std::vector<std::pair<std::wstring, std::wstring>> lists = ReadIptv();
    if (index < 0 || static_cast<size_t>(index) >= lists.size()) return;
    const std::wstring name = lists[static_cast<size_t>(index)].first, link = lists[static_cast<size_t>(index)].second;
    lists.erase(lists.begin() + index);
    if (const LSTATUS status = WriteIptv(lists)) {
        Report(dlg, Tr(L"Remove list"), status);
        return;
    }
    StopUpdate(dlg, view);
    if (std::none_of(lists.begin(), lists.end(), [&](const auto& other) { return other.second == link; }))
        iptv::RemoveChecked(iptv::CheckedName(link));
    FillIptvCombo(dlg, view, index);
    SaveListChoice(dlg, view);
    LoadChannels(dlg, view);
    Notice(dlg, TrFormat(L"List “%ls” removed.", name.c_str()));
}

void ScanDrive(HWND dlg, PlayerView& view) {
    if (view.scanCancel) view.scanCancel->store(true);
    view.scanCancel.reset();
    const unsigned token = ++view.scanToken;
    view.files.clear();
    RefreshRows(dlg, view);
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    if (index < 0 || static_cast<size_t>(index) >= view.drives.size()) return;
    const external::Drive drive = view.drives[static_cast<size_t>(index)];
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    view.scanCancel = cancel;
    Notice(dlg, TrFormat(L"Scanning %ls…", external::DriveName(drive).c_str()));
    StartThread([dlg, token, drive, cancel] {
        auto reply = std::make_unique<ScanReply>();
        reply->token = token;
        reply->drive = drive.root;
        reply->result = external::Scan(drive.root, cancel.get());
        if (!cancel->load()) PostResult(dlg, WM_APP_SCAN, std::move(reply));
    });
}

void RefreshDrives(HWND dlg, PlayerView& view, bool rescan) {
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    const std::wstring previous =
        index >= 0 && static_cast<size_t>(index) < view.drives.size() ? view.drives[static_cast<size_t>(index)].root : L"";
    view.drives = external::Drives();
    const HWND combo = GetDlgItem(dlg, IDC_PLAYER_GENRE);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    int select = view.drives.empty() ? -1 : 0;
    for (size_t i = 0; i < view.drives.size(); ++i) {
        AddItem(dlg, IDC_PLAYER_GENRE, external::DriveName(view.drives[i]).c_str());
        if (view.drives[i].root == previous) select = static_cast<int>(i);
    }
    SendMessageW(combo, CB_SETCURSEL, select, 0);
    const std::wstring now = select >= 0 ? view.drives[static_cast<size_t>(select)].root : L"";
    if (rescan || now != previous) ScanDrive(dlg, view);
    if (view.drives.empty() && (rescan || !previous.empty()))
        Notice(dlg, Tr(L"No external media: connect a USB key, a memory card or a disc."));
}

std::wstring PlaceKey(const local::Place& place) { return place.kind == local::Place::Kind::Computer ? std::wstring() : place.path.wstring(); }

// Fills the place list; the place searched last stays chosen while it exists, else the entire computer is.
void FillPlaces(HWND dlg, PlayerView& view, std::vector<local::Place> places) {
    view.places = std::move(places);
    const HWND combo = GetDlgItem(dlg, IDC_PLAYER_GENRE);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    size_t select = 0;
    for (size_t i = 0; i < view.places.size(); ++i) {
        AddItem(dlg, IDC_PLAYER_GENRE, view.places[i].name.c_str());
        if (!view.localPlace.empty() && PlaceKey(view.places[i]) == view.localPlace) select = i;
    }
    SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(view.places.empty() ? -1 : static_cast<int>(select)), 0);
    const std::wstring now = view.places.empty() ? std::wstring() : PlaceKey(view.places[select]);
    if (now != view.localPlace) view.localAt = 0; // the place went away: the list that was kept no longer holds
    view.localPlace = now;
}

// Appends the rows of localFiles[from..] to the list: what is shown, the selection and the scroll position stay as they are.
void AppendLocalRows(HWND dlg, PlayerView& view, size_t from) {
    const std::wstring filter = text::CleanQuery(Text(dlg, IDC_PLAYER_SEARCH));
    const HWND list = GetDlgItem(dlg, IDC_PLAYER_STATIONS);
    const size_t added = view.localFiles.size() - from;
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(list, LB_INITSTORAGE, added, added * 96 * sizeof(wchar_t));
    for (size_t i = from; i < view.localFiles.size(); ++i) {
        Item row = FileRow(view.localFiles[i], true);
        if (!filter.empty() && !text::Contains(row.label, filter)) continue;
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(row.label.c_str()));
        view.rows.push_back(std::move(row));
    }
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, nullptr, TRUE);
    UpdateControls(dlg, view);
}

// Searches the place chosen on a thread that reports the files as it finds them: the user's folders come first, so the list
// fills at once and the rest of the computer follows.
void ScanLocal(HWND dlg, PlayerView& view) {
    if (view.scanCancel) view.scanCancel->store(true);
    view.scanCancel.reset();
    const unsigned token = ++view.scanToken;
    view.localFiles.clear();
    view.localAt = 0;
    RefreshRows(dlg, view);
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    if (index < 0 || static_cast<size_t>(index) >= view.places.size()) return;
    const local::Place& place = view.places[static_cast<size_t>(index)];
    view.localPlace = PlaceKey(place);
    std::vector<std::filesystem::path> roots = local::Roots(view.places, static_cast<size_t>(index));
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    view.scanCancel = cancel;
    Notice(dlg, place.kind == local::Place::Kind::Computer ? std::wstring(Tr(L"Searching this computer…"))
                                                           : TrFormat(L"Searching %ls…", place.name.c_str()));
    StartThread([dlg, token, roots = std::move(roots), cancel] {
        const auto post = [&](std::vector<std::filesystem::path> files, bool done, bool truncated) {
            auto batch = std::make_unique<LocalBatch>();
            batch->token = token;
            batch->files = std::move(files);
            batch->done = done;
            batch->truncated = truncated;
            PostResult(dlg, WM_APP_LOCAL, std::move(batch));
        };
        local::Options options;
        options.roots = roots;
        const local::Result result = local::Scan(options, cancel.get(), [&](const std::vector<std::filesystem::path>& files, size_t from) {
            post(std::vector<std::filesystem::path>(files.begin() + static_cast<std::ptrdiff_t>(from), files.end()), false, false);
        });
        if (!cancel->load()) post({}, true, result.truncated);
    });
}

void LocalFound(HWND dlg, PlayerView& view, LocalBatch& batch) {
    const size_t from = view.localFiles.size();
    view.localFiles.insert(view.localFiles.end(), std::make_move_iterator(batch.files.begin()), std::make_move_iterator(batch.files.end()));
    if (view.localFiles.size() > from) AppendLocalRows(dlg, view, from);
    const int count = static_cast<int>(view.localFiles.size());
    if (!batch.done) {
        Notice(dlg, TrFormat(L"Searching… %d media files found.", count));
        return;
    }
    view.scanCancel.reset();
    view.localAt = GetTickCount64();
    if (batch.truncated) Notice(dlg, TrFormat(L"The first %d media files are listed: choose a folder or a drive to narrow the search.", count));
    else Notice(dlg, TrFormat(L"%d media files found.", count));
}

// A drive was plugged or removed: the place list follows, and the search starts again if the place it covered is gone.
void RefreshPlaces(HWND dlg, PlayerView& view) {
    std::vector<local::Place> now = local::Places();
    const bool same = now.size() == view.places.size() &&
                      std::equal(now.begin(), now.end(), view.places.begin(), [](const local::Place& a, const local::Place& b) {
                          return a.kind == b.kind && a.path == b.path && a.name == b.name;
                      });
    if (same) return;
    const std::wstring previous = view.localPlace;
    FillPlaces(dlg, view, std::move(now));
    if (view.localPlace != previous) ScanLocal(dlg, view);
}

constexpr size_t kBreadcrumbChars = 80;

// "Server › Folder › Subfolder"; a long path keeps the server and the folders nearest to the list.
std::wstring NetworkNote(const PlayerView& view) {
    const auto& trail = view.netTrail;
    if (trail.empty()) return Tr(L"DLNA media servers and Windows shared folders. Double-click a folder to open it.");
    const auto join = [&](size_t first) {
        std::wstring text = trail.front().title;
        if (first > 1) text += L" \u203A \u2026";
        for (size_t i = first; i < trail.size(); ++i) text += L" \u203A " + trail[i].title;
        return text;
    };
    size_t first = 1;
    std::wstring text = join(first);
    while (text.size() > kBreadcrumbChars && first + 1 < trail.size()) text = join(++first);
    return text;
}

// Shows the list and the breadcrumb. An empty list says why: `failure`, else what was asked.
void ShowNetworkRows(HWND dlg, PlayerView& view, const std::wstring& failure = {}) {
    if (!(view.netResults ? view.netFound : view.netEntries).empty()) view.hint.clear();
    else if (!failure.empty()) view.hint = failure;
    else view.hint = view.netResults ? Tr(L"No result.") : Tr(L"This folder is empty.");
    RefreshRows(dlg, view);
    SetText(dlg, IDC_PLAYER_NOTE, NetworkNote(view));
}

int ServerRank(const netmedia::Server& server) {
    if (server.added) return 3;
    if (server.kind == netmedia::Kind::Upnp) return 0;
    return server.mapped ? 1 : 2;
}

void SortServers(std::vector<netmedia::Server>& servers) {
    std::stable_sort(servers.begin(), servers.end(),
                     [](const netmedia::Server& a, const netmedia::Server& b) { return ServerRank(a) < ServerRank(b); });
}

// The shares typed by the user come from the registry; one at the place of a discovered computer replaces it.
void LoadShares(PlayerView& view) {
    std::erase_if(view.netServers, [](const netmedia::Server& server) { return server.added; });
    for (const std::wstring& path : ReadShares()) {
        std::erase_if(view.netServers, [&](const netmedia::Server& server) { return _wcsicmp(server.id.c_str(), path.c_str()) == 0; });
        view.netServers.push_back(netmedia::ShareServer(path));
    }
    SortServers(view.netServers);
}

// A discovery answered: the servers of its kind are replaced, except the one being browsed, which may only be asleep.
void MergeServers(PlayerView& view, netmedia::Kind kind, std::vector<netmedia::Server> found) {
    std::erase_if(view.netServers, [&](const netmedia::Server& server) {
        return !server.added && server.kind == kind && server.id != view.netServer;
    });
    for (auto& server : found) {
        const auto same = std::find_if(view.netServers.begin(), view.netServers.end(),
                                       [&](const netmedia::Server& other) { return other.id == server.id; });
        if (same == view.netServers.end()) view.netServers.push_back(std::move(server));
        else if (!same->added) *same = std::move(server);
    }
    SortServers(view.netServers);
}

// Refilled only when the servers changed, so that an open drop-down list stays open.
void FillServers(HWND dlg, PlayerView& view) {
    std::wstring shown;
    for (const auto& server : view.netServers) shown += server.id + L'\n' + netmedia::Label(server) + L'\n';
    const HWND combo = GetDlgItem(dlg, IDC_PLAYER_GENRE);
    if (shown != view.netShown) {
        SendMessageW(combo, CB_RESETCONTENT, 0, 0);
        for (const auto& server : view.netServers) AddItem(dlg, IDC_PLAYER_GENRE, netmedia::Label(server).c_str());
        view.netShown = std::move(shown);
    }
    const auto found = std::find_if(view.netServers.begin(), view.netServers.end(),
                                    [&](const netmedia::Server& server) { return server.id == view.netServer; });
    const int select = found == view.netServers.end() ? -1 : static_cast<int>(found - view.netServers.begin());
    if (SendMessageW(combo, CB_GETCURSEL, 0, 0) != select) SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(select), 0);
}

// Lists a folder of the current server; the page shows it, and `trail`, when the answer comes.
void BrowseNetwork(HWND dlg, PlayerView& view, std::vector<NetStep> trail, std::wstring select) {
    const netmedia::Server* found = FindServer(view, view.netServer);
    if (!found || trail.empty()) return;
    if (view.netCancel) view.netCancel->store(true);
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    view.netCancel = cancel;
    const unsigned token = ++view.netToken;
    view.netSelect = std::move(select);
    Notice(dlg, TrFormat(L"Opening %ls…", trail.back().title.c_str()));
    const bool started = StartThread([dlg, token, cancel, server = *found, trail = std::move(trail)]() mutable {
        auto reply = std::make_unique<NetworkReply>();
        reply->token = token;
        reply->server = server.id;
        reply->listing = netmedia::Browse(server, trail.back().node, *cancel);
        reply->trail = std::move(trail);
        if (!cancel->load()) PostResult(dlg, WM_APP_NETWORK, std::move(reply));
    });
    if (!started) Notice(dlg, TrFormat(L"This location cannot be read (error 0x%08lX).", static_cast<unsigned long>(E_OUTOFMEMORY)));
}

// Looks for the words in the folder shown and below.
void SearchNetwork(HWND dlg, PlayerView& view, const std::wstring& text) {
    const netmedia::Server* found = FindServer(view, view.netServer);
    if (!found || view.netTrail.empty()) {
        Notice(dlg, Tr(L"Pick a server first."));
        return;
    }
    if (view.netCancel) view.netCancel->store(true);
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    view.netCancel = cancel;
    const unsigned token = ++view.netToken;
    view.netSelect.clear();
    Notice(dlg, TrFormat(L"Searching %ls…", found->name.c_str()));
    const bool started = StartThread([dlg, token, cancel, server = *found, node = view.netTrail.back().node, text] {
        auto reply = std::make_unique<NetworkReply>();
        reply->token = token;
        reply->server = server.id;
        reply->search = true;
        reply->listing = netmedia::Search(server, node, text, *cancel);
        if (!cancel->load()) PostResult(dlg, WM_APP_NETWORK, std::move(reply));
    });
    if (!started) Notice(dlg, TrFormat(L"This location cannot be read (error 0x%08lX).", static_cast<unsigned long>(E_OUTOFMEMORY)));
}

void ForgetFolders(PlayerView& view) {
    view.netTrail.clear();
    view.netEntries.clear();
    view.netFound.clear();
    view.netResults = false;
}

// Shows the root of a server of the combo.
void OpenServer(HWND dlg, PlayerView& view, size_t index) {
    const netmedia::Server& server = view.netServers[index];
    view.netServer = server.id;
    ForgetFolders(view);
    SendDlgItemMessageW(dlg, IDC_PLAYER_GENRE, CB_SETCURSEL, index, 0);
    ShowNetworkRows(dlg, view, TrFormat(L"Opening %ls…", server.name.c_str()));
    BrowseNetwork(dlg, view, {{netmedia::Root(server), server.name}}, {});
}

// The combo lists the servers; with none chosen yet the first one opens.
void ShowServers(HWND dlg, PlayerView& view) {
    FillServers(dlg, view);
    if (FindServer(view, view.netServer)) return;
    view.netServer.clear(); // a server that is gone leaves nothing behind on the page
    ForgetFolders(view);
    if (!view.netServers.empty()) {
        OpenServer(dlg, view, 0);
        return;
    }
    const bool searching = view.netPending > 0;
    ShowNetworkRows(dlg, view, searching ? Tr(L"Looking for media servers…") : Tr(L"No server found. Add a shared folder."));
    if (!searching) Notice(dlg, Tr(L"No server found. Add a shared folder."));
}

void DiscoverNetwork(HWND dlg, PlayerView& view) {
    const unsigned token = ++view.netScanToken;
    view.netPending = 0;
    for (const netmedia::Kind kind : {netmedia::Kind::Upnp, netmedia::Kind::Windows}) {
        const bool started = StartThread([dlg, token, kind] {
            auto reply = std::make_unique<NetworkReply>();
            reply->token = token;
            reply->discovery = true;
            reply->kind = kind;
            std::wstring ignored;
            reply->servers = netmedia::Discover(kind, ignored);
            PostResult(dlg, WM_APP_NETWORK, std::move(reply));
        });
        if (started) ++view.netPending;
    }
    if (view.netPending) Notice(dlg, Tr(L"Looking for media servers…"));
}

// A folder opens, or the way back: out of the search results, else to the parent folder.
void OpenNetworkRow(HWND dlg, PlayerView& view, const Item& row) {
    if (row.nav == Item::Nav::Open) {
        std::vector<NetStep> trail = view.netTrail;
        trail.push_back({row.node, row.title});
        BrowseNetwork(dlg, view, std::move(trail), {});
    } else if (view.netResults) {
        view.netResults = false;
        ShowNetworkRows(dlg, view);
    } else if (view.netTrail.size() > 1) {
        const std::wstring left = view.netTrail.back().node;
        std::vector<NetStep> trail = view.netTrail;
        trail.pop_back();
        BrowseNetwork(dlg, view, std::move(trail), left);
    }
}

// Words: search below the folder shown. Nothing typed: the folder is read again and the servers are looked for again.
void FindNetwork(HWND dlg, PlayerView& view) {
    const std::wstring words = text::CleanQuery(Text(dlg, IDC_PLAYER_SEARCH));
    if (!words.empty()) {
        SearchNetwork(dlg, view, words);
        return;
    }
    DiscoverNetwork(dlg, view);
    if (view.netResults) {
        view.netResults = false;
        ShowNetworkRows(dlg, view);
    }
    if (!view.netTrail.empty()) BrowseNetwork(dlg, view, view.netTrail, {});
    else if (const netmedia::Server* server = FindServer(view, view.netServer))
        OpenServer(dlg, view, static_cast<size_t>(server - view.netServers.data()));
}

void ServerChosen(HWND dlg, PlayerView& view) {
    const int index = Selected(dlg, IDC_PLAYER_GENRE);
    if (index >= 0 && static_cast<size_t>(index) < view.netServers.size()) OpenServer(dlg, view, static_cast<size_t>(index));
}

// The shared folder typed in the link field becomes a server of the list.
void AddShare(HWND dlg, PlayerView& view) {
    const std::wstring path = netmedia::NormalizeShare(Text(dlg, IDC_PLAYER_URL));
    if (path.empty()) {
        Notice(dlg, TrFormat(L"Type a shared folder in the Link box, for example %ls.", L"\\\\server\\music"));
        SetFocus(GetDlgItem(dlg, IDC_PLAYER_URL));
        return;
    }
    std::vector<std::wstring> shares = ReadShares();
    auto same = std::find_if(shares.begin(), shares.end(), [&](const std::wstring& other) { return _wcsicmp(other.c_str(), path.c_str()) == 0; });
    const bool added = same == shares.end();
    if (added) {
        shares.push_back(path);
        if (const LSTATUS status = WriteShares(shares)) {
            Report(dlg, Tr(L"Add share"), status);
            return;
        }
        same = shares.end() - 1;
    }
    LoadShares(view);
    FillServers(dlg, view);
    const netmedia::Server* server = FindServer(view, *same);
    if (!server) return;
    const std::wstring name = server->name;
    OpenServer(dlg, view, static_cast<size_t>(server - view.netServers.data()));
    if (added) Notice(dlg, TrFormat(L"Share “%ls” added.", name.c_str()));
}

void RemoveShare(HWND dlg, PlayerView& view) {
    const netmedia::Server* server = FindServer(view, view.netServer);
    if (!server || !server->added) return;
    const std::wstring id = server->id, name = server->name;
    std::vector<std::wstring> shares = ReadShares();
    std::erase_if(shares, [&](const std::wstring& other) { return _wcsicmp(other.c_str(), id.c_str()) == 0; });
    if (const LSTATUS status = WriteShares(shares)) {
        Report(dlg, Tr(L"Remove share"), status);
        return;
    }
    if (view.netCancel) view.netCancel->store(true);
    ++view.netToken;
    view.netServer.clear();
    ForgetFolders(view);
    LoadShares(view);
    DiscoverNetwork(dlg, view); // the computer that the share stood for is listed again
    ShowServers(dlg, view);
    Notice(dlg, TrFormat(L"Share “%ls” removed.", name.c_str()));
}

void NetworkListed(HWND dlg, PlayerView& view, NetworkReply& reply) {
    if (reply.token != view.netToken || reply.server != view.netServer) return;
    netmedia::Listing& listing = reply.listing;
    const std::wstring failure = FAILED(listing.error) ? netmedia::ErrorText(listing) : std::wstring();
    if (reply.search) {
        view.netFound = std::move(listing.entries);
        view.netResults = true;
    } else {
        view.netTrail = std::move(reply.trail);
        view.netEntries = std::move(listing.entries);
        view.netResults = false;
    }
    SendDlgItemMessageW(dlg, IDC_PLAYER_STATIONS, LB_SETCURSEL, static_cast<WPARAM>(-1), 0);
    ShowNetworkRows(dlg, view, failure);
    for (size_t i = 0; i < view.rows.size() && !view.netSelect.empty(); ++i)
        if (view.rows[i].nav == Item::Nav::Open && view.rows[i].node == view.netSelect)
            SendDlgItemMessageW(dlg, IDC_PLAYER_STATIONS, LB_SETCURSEL, i, 0);
    view.netSelect.clear();
    UpdateControls(dlg, view);
    const int count = static_cast<int>((reply.search ? view.netFound : view.netEntries).size());
    if (!failure.empty()) Notice(dlg, failure);
    else if (listing.truncated) Notice(dlg, Tr(L"Too many items: the list is incomplete."));
    else if (reply.search) Notice(dlg, count ? TrFormat(L"%d results.", count) : std::wstring(Tr(L"No result.")));
    else Notice(dlg, TrFormat(L"%d items.", count));
}

void NetworkDone(HWND dlg, PlayerView& view, NetworkReply& reply) {
    if (!reply.discovery) {
        NetworkListed(dlg, view, reply);
        return;
    }
    if (reply.token != view.netScanToken) return;
    if (view.netPending > 0) --view.netPending;
    MergeServers(view, reply.kind, std::move(reply.servers));
    ShowServers(dlg, view);
}

void PlayAll(HWND dlg, PlayerView& view) {
    if (view.rows.empty()) return;
    view.list = view.rows;
    view.index = 0;
    view.context = Context::List;
    view.autoAdvance = true;
    SendDlgItemMessageW(dlg, IDC_PLAYER_STATIONS, LB_SETCURSEL, 0, 0);
    PlayItem(dlg, view, view.list.front());
}

void AddToQueue(HWND dlg, PlayerView& view, std::vector<Item> items) {
    if (items.empty()) return;
    if (std::any_of(items.begin(), items.end(), [](const Item& item) {
        const auto kind = media::ClassifyLink(item.url);
        return kind == media::LinkKind::Empty || kind == media::LinkKind::Unsupported;
    })) {
        Notice(dlg, Tr(L"Invalid or unsupported link."));
        return;
    }
    if (std::any_of(items.begin(), items.end(), [](const Item& item) {
        return media::ClassifyLink(item.url) == media::LinkKind::WebPage &&
               online::ParseServiceLink(item.url).service == online::Service::None;
    })) {
        Notice(dlg, Tr(L"This page opens in a browser and cannot play in the queue."));
        return;
    }
    if (view.queue.size() >= kQueueLimit) {
        Notice(dlg, TrFormat(L"The queue is full (%d items).", static_cast<int>(kQueueLimit)));
        return;
    }
    if (items.size() > kQueueLimit - view.queue.size()) items.resize(kQueueLimit - view.queue.size());
    const std::wstring first = items.front().title.empty() ? media::LinkTitle(items.front().url) : items.front().title;
    const int count = static_cast<int>(items.size());
    for (auto& item : items) {
        if (item.title.empty()) item.title = media::LinkTitle(item.url);
        item.label.clear();
        view.queue.push_back(std::move(item));
    }
    if (view.source == Source::Queue) RefreshRows(dlg, view);
    else UpdateControls(dlg, view);
    if (count == 1) Notice(dlg, TrFormat(L"“%ls” added to the queue.", first.c_str()));
    else Notice(dlg, TrFormat(L"%d items added to the queue.", count));
}

// The field mirrors the selected row; a newly typed address must win over the previous selection.
void Enqueue(HWND dlg, PlayerView& view) {
    const std::wstring link = media::NormalizeLink(Text(dlg, IDC_PLAYER_URL));
    if (const Item* row = SelectedRow(dlg, view); row && (link.empty() || row->url == link)) {
        AddToQueue(dlg, view, {*row});
        return;
    }
    if ((view.engine || view.webActive) && !view.current.url.empty() && (link.empty() || link == view.current.url)) {
        AddToQueue(dlg, view, {view.current});
        return;
    }
    if (link.empty()) {
        Notice(dlg, Tr(L"Enter a link or choose a station."));
        return;
    }
    AddToQueue(dlg, view, {Item{.title = media::LinkTitle(link), .url = link}});
}

void RemoveQueued(HWND dlg, PlayerView& view) {
    const int row = static_cast<int>(SendDlgItemMessageW(dlg, IDC_PLAYER_STATIONS, LB_GETCURSEL, 0, 0));
    const Item* selected = SelectedRow(dlg, view);
    if (!selected || selected->origin >= view.queue.size()) return;
    const size_t origin = selected->origin;
    view.queue.erase(view.queue.begin() + static_cast<ptrdiff_t>(origin));
    if (view.context == Context::Queue && view.index >= static_cast<ptrdiff_t>(origin)) --view.index; // the next item stays the next one
    RefreshRows(dlg, view);
    if (!view.rows.empty())
        SendDlgItemMessageW(dlg, IDC_PLAYER_STATIONS, LB_SETCURSEL, std::min(row, static_cast<int>(view.rows.size()) - 1), 0);
    UpdateControls(dlg, view);
}

void ClearQueue(HWND dlg, PlayerView& view) {
    view.queue.clear();
    if (view.context == Context::Queue) {
        view.context = Context::None;
        view.index = -1;
    }
    RefreshRows(dlg, view);
    Notice(dlg, Tr(L"The queue is empty."));
}

void SaveQueue(HWND dlg, PlayerView& view) {
    if (view.queue.empty()) {
        Notice(dlg, Tr(L"The queue is empty."));
        return;
    }
    ComPtr<IFileSaveDialog> picker;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) return;
    const COMDLG_FILTERSPEC types[] = {{Tr(L"Playlists"), L"*.m3u8"}};
    picker->SetFileTypes(static_cast<UINT>(std::size(types)), types);
    picker->SetDefaultExtension(L"m3u8");
    picker->SetFileName(L"Maximus.m3u8");
    DWORD options = 0;
    if (SUCCEEDED(picker->GetOptions(&options))) picker->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_OVERWRITEPROMPT);
    ComPtr<IShellItem> item;
    if (FAILED(picker->Show(GetAncestor(dlg, GA_ROOT))) || FAILED(picker->GetResult(&item))) return;
    PWSTR chosen = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &chosen)) || !chosen) return;
    const std::wstring path = chosen;
    CoTaskMemFree(chosen);
    std::vector<media::Entry> entries;
    for (const auto& queued : view.queue) entries.push_back({.title = queued.title, .url = queued.url});
    const std::string bytes = net::WideToUtf8(media::WritePlaylist(entries));
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    LSTATUS status = ERROR_SUCCESS;
    if (file == INVALID_HANDLE_VALUE) status = static_cast<LSTATUS>(GetLastError());
    else {
        DWORD written = 0;
        if (!WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)) status = static_cast<LSTATUS>(GetLastError());
        else if (written != bytes.size()) status = ERROR_WRITE_FAULT;
        CloseHandle(file);
    }
    if (status) Report(dlg, Tr(L"Save…"), status);
    else Notice(dlg, TrFormat(L"Playlist saved: %ls", path.c_str()));
}

void LoadSubtitleFile(HWND dlg, PlayerView& view, const std::filesystem::path& path) {
    if (!view.engine || !view.video) {
        Notice(dlg, Tr(L"Play a video first, then open its subtitles."));
        return;
    }
    std::vector<subtitles::Cue> cues;
    if (!subtitles::LoadSubtitles(path, cues) || cues.empty()) {
        Notice(dlg, Tr(L"This subtitle file cannot be read."));
        return;
    }
    view.cues = std::move(cues);
    video::EnableSubtitles(Panel(dlg), true);
    Notice(dlg, TrFormat(L"Subtitles: %ls", path.filename().c_str()));
}

void OpenFiles(HWND dlg, PlayerView& view) {
    ComPtr<IFileOpenDialog> picker;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) return;
    const std::wstring media = formats::OpenFileFilter(), playlists = formats::PlaylistPatterns();
    const COMDLG_FILTERSPEC types[] = {{Tr(L"Media files"), media.c_str()},
                                       {Tr(L"Subtitles"), subtitles::OpenPatterns()},
                                       {Tr(L"Playlists"), playlists.c_str()},
                                       {Tr(L"All files"), L"*.*"}};
    picker->SetFileTypes(static_cast<UINT>(std::size(types)), types);
    DWORD options = 0;
    if (SUCCEEDED(picker->GetOptions(&options)))
        picker->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_ALLOWMULTISELECT);
    ComPtr<IShellItemArray> chosen;
    if (FAILED(picker->Show(GetAncestor(dlg, GA_ROOT))) || FAILED(picker->GetResults(&chosen))) return;
    DWORD count = 0;
    chosen->GetCount(&count);
    std::vector<std::wstring> paths;
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IShellItem> item;
        PWSTR path = nullptr;
        if (FAILED(chosen->GetItemAt(i, &item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) continue;
        paths.emplace_back(path);
        CoTaskMemFree(path);
    }
    if (paths.empty()) return;
    if (paths.size() == 1) {
        if (subtitles::IsSubtitleFile(paths.front())) LoadSubtitleFile(dlg, view, paths.front());
        else PlayLink(dlg, view, paths.front());
        return;
    }
    std::vector<Item> items;
    for (const auto& path : paths)
        if (!subtitles::IsSubtitleFile(path))
            items.push_back({.title = std::filesystem::path(path).stem().wstring(), .url = path});
    const size_t start = view.queue.size();
    AddToQueue(dlg, view, std::move(items));
    if (view.queue.size() > start && !view.engine && !view.webActive) {
        view.context = Context::Queue;
        view.index = static_cast<ptrdiff_t>(start);
        PlayItem(dlg, view, view.queue[start]);
        if (view.source == Source::Queue) RefreshRows(dlg, view);
    }
}

int PopupAt(HWND dlg, int id, HMENU menu) {
    RECT button{};
    GetWindowRect(GetDlgItem(dlg, id), &button);
    const int command = static_cast<int>(
        TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, button.left, button.bottom, dlg, nullptr));
    DestroyMenu(menu);
    return command;
}

bool SamePath(std::wstring_view a, std::wstring_view b) {
    return !a.empty() && CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// The local file behind an item when its tags can be edited; empty otherwise.
std::wstring EditablePath(const Item& item) {
    const std::wstring path = LocalPath(item.url);
    return !path.empty() && tags::Supports(path) ? path : std::wstring();
}

// The items that show this file read its tags again, after they were saved.
void RefreshTags(HWND dlg, PlayerView& view, const std::wstring& path) {
    const auto reread = [&](Item& item) {
        if (!SamePath(LocalPath(item.url), path)) return;
        item.title = std::filesystem::path(path).stem().wstring();
        item.artist.clear();
        item.album.clear();
        ReadTags(path, item);
    };
    reread(view.current);
    for (Item& item : view.queue) reread(item);
    for (Item& item : view.list) reread(item);
    for (Item& item : view.entries) reread(item);
    RefreshRows(dlg, view);
}

// Edits the tags of a local file. The engine holds the file it plays: it lets go of it just before the tags are written
// (the editor calls `release`) and starts the file again where it was.
void EditFileTags(HWND dlg, PlayerView& view, const std::wstring& path) {
    bool released = false, paused = false;
    double position = 0.0;
    Item item;
    const bool saved = EditTags(dlg, path, [&] {
        if (released || !view.engine || !SamePath(LocalPath(view.current.url), path)) return;
        released = true;
        item = view.current;
        position = std::max(0.0, view.engine->GetCurrentTime());
        paused = view.engine->IsPaused() != FALSE;
        ResetMedia(dlg, view);
    });
    if (!IsWindow(dlg) || ViewOf(dlg) != &view) return; // the studio was closed meanwhile
    if (released) {
        view.resumeUrl = item.url;
        view.resumeAt = position;
        view.resumePaused = paused;
        StartTrack(dlg, view, std::move(item));
    }
    if (!saved) return;
    RefreshTags(dlg, view, path);
    Notice(dlg, TrFormat(L"Tags saved: %ls", std::filesystem::path(path).filename().c_str()));
}

// Right click, or the menu key, in the library list or on the picture: the tags of a local file.
bool ContextMenu(HWND dlg, PlayerView& view, HWND source, LPARAM position) {
    const HWND list = GetDlgItem(dlg, IDC_PLAYER_STATIONS), panel = Panel(dlg);
    const bool keyboard = position == static_cast<LPARAM>(-1);
    POINT at{static_cast<short>(LOWORD(position)), static_cast<short>(HIWORD(position))};
    std::wstring path;
    if (source == list) {
        int index = -1;
        if (keyboard) {
            index = static_cast<int>(SendMessageW(list, LB_GETCURSEL, 0, 0));
            RECT row{};
            if (index >= 0 && SendMessageW(list, LB_GETITEMRECT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(&row)) != LB_ERR) {
                at = {row.left + 8, row.bottom};
                ClientToScreen(list, &at);
            }
        } else {
            POINT client = at;
            ScreenToClient(list, &client);
            const LRESULT hit = SendMessageW(list, LB_ITEMFROMPOINT, 0, MAKELPARAM(client.x, client.y));
            if (!HIWORD(hit)) index = LOWORD(hit);
        }
        if (index < 0 || static_cast<size_t>(index) >= view.rows.size()) return false;
        SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(index), 0); // the row under the pointer becomes the selection
        SetText(dlg, IDC_PLAYER_URL, view.rows[static_cast<size_t>(index)].url);
        UpdateControls(dlg, view);
        path = EditablePath(view.rows[static_cast<size_t>(index)]);
    } else if (source == panel || IsChild(panel, source)) {
        path = EditablePath(view.current);
        if (keyboard) {
            RECT area{};
            GetWindowRect(panel, &area);
            at = {area.left + 8, area.top + 8};
        }
    } else {
        return false;
    }
    if (path.empty()) return false;
    const HMENU menu = CreatePopupMenu();
    if (!menu) return false;
    AppendMenuW(menu, MF_STRING, 1, Tr(L"Edit tags…"));
    const int command = static_cast<int>(TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, at.x, at.y, dlg, nullptr));
    DestroyMenu(menu);
    if (command == 1) EditFileTags(dlg, view, path);
    return true;
}

void SubtitlesMenu(HWND dlg, PlayerView& view) {
    const HWND panel = Panel(dlg);
    const HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING | (video::SubtitlesEnabled(panel) ? MF_CHECKED : 0) | (view.cues.empty() ? MF_GRAYED : 0), 1,
                Tr(L"Show subtitles"));
    AppendMenuW(menu, MF_STRING, 2, Tr(L"Open subtitle file…"));
    switch (PopupAt(dlg, IDC_PLAYER_SUBTITLES, menu)) {
    case 1: {
        const bool enable = !video::SubtitlesEnabled(panel);
        video::EnableSubtitles(panel, enable);
        if (!enable) video::SetSubtitle(panel, L"");
        break;
    }
    case 2: {
        const COMDLG_FILTERSPEC types[] = {{Tr(L"Subtitles"), subtitles::OpenPatterns()}, {Tr(L"All files"), L"*.*"}};
        if (const std::wstring path = PickFile(dlg, types, static_cast<UINT>(std::size(types))); !path.empty())
            LoadSubtitleFile(dlg, view, path);
        break;
    }
    default:
        break;
    }
}

void DiscoverDevices(HWND dlg, PlayerView& view) {
    if (view.castBusy) return;
    view.castBusy = true;
    UpdateControls(dlg, view);
    Notice(dlg, Tr(L"Looking for devices…"));
    const bool started = StartThread([dlg] {
        auto reply = std::make_unique<CastReply>();
        reply->discovery = true;
        reply->renderers = cast::Discover(kDiscoveryMs, reply->message);
        PostResult(dlg, WM_APP_CAST, std::move(reply));
    });
    if (!started) {
        view.castBusy = false;
        UpdateControls(dlg, view);
    }
}

void CastTo(HWND dlg, PlayerView& view, const cast::Renderer& renderer) {
    if (view.webActive) {
        Notice(dlg, Tr(L"Online players cannot be cast; use Wireless display (Miracast)."));
        return;
    }
    if (!view.engine || view.current.url.empty()) {
        Notice(dlg, Tr(L"Play something first, then cast it."));
        return;
    }
    StopCasting(view);
    std::wstring url = view.current.url;
    const std::wstring path = LocalPath(url);
    if (!path.empty()) { // local file: served only for the duration of the cast, and only to the device
        const HRESULT hr = view.fileServer.Serve(path, media::LinkHost(renderer.control), url);
        if (FAILED(hr)) {
            Notice(dlg, TrFormat(L"Casting failed: %ls", HexCode(hr).c_str()));
            return;
        }
    }
    const std::wstring mime = cast::MimeType(path.empty() ? view.current.url : path, view.video);
    const bool live = EngineLive(view) || view.current.live;
    const unsigned token = view.castToken;
    view.castBusy = true;
    UpdateControls(dlg, view);
    Notice(dlg, TrFormat(L"Connecting to %ls…", renderer.name.c_str()));
    const bool started = StartThread([dlg, token, renderer, url, title = view.current.title, mime, live] {
        auto reply = std::make_unique<CastReply>();
        reply->token = token;
        reply->renderer = renderer;
        reply->error = cast::Play(renderer, url, title, mime, live, reply->message);
        PostResult(dlg, WM_APP_CAST, std::move(reply));
    });
    if (!started) {
        view.castBusy = false;
        view.fileServer.Close();
        UpdateControls(dlg, view);
    }
}

void ShowCastMenu(HWND dlg, PlayerView& view) {
    const HMENU menu = CreatePopupMenu();
    if (!menu) return;
    constexpr int kFirstDevice = 100;
    for (size_t i = 0; i < view.renderers.size(); ++i) {
        const bool current = view.casting && view.casting->udn == view.renderers[i].udn;
        AppendMenuW(menu, MF_STRING | (current ? MF_CHECKED : 0), kFirstDevice + static_cast<UINT>(i), view.renderers[i].name.c_str());
    }
    if (view.renderers.empty()) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, Tr(L"No device found"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 1, Tr(L"Wireless display (Miracast)…"));
    if (view.casting) AppendMenuW(menu, MF_STRING, 2, Tr(L"Stop casting"));
    const int command = PopupAt(dlg, IDC_PLAYER_CAST, menu);
    if (command == 1) Launch(dlg, cast::kCastSettingsUri);
    else if (command == 2) {
        StopCasting(view);
        Notice(dlg, Tr(L"Casting stopped."));
        UpdateControls(dlg, view);
    } else if (command >= kFirstDevice && static_cast<size_t>(command - kFirstDevice) < view.renderers.size()) {
        const cast::Renderer renderer = view.renderers[static_cast<size_t>(command - kFirstDevice)];
        CastTo(dlg, view, renderer);
    }
}

void CastDone(HWND dlg, PlayerView& view, CastReply& reply) {
    view.castBusy = false;
    if (reply.discovery) {
        view.renderers = std::move(reply.renderers);
        UpdateControls(dlg, view);
        if (view.visible && !view.closing) ShowCastMenu(dlg, view);
        return;
    }
    if (reply.token != view.castToken) { // cast stopped in the meantime: the device must not keep playing
        if (SUCCEEDED(reply.error))
            StartThread([renderer = reply.renderer] {
                std::wstring ignored;
                cast::Stop(renderer, ignored);
            });
        UpdateControls(dlg, view);
        return;
    }
    if (FAILED(reply.error)) {
        view.fileServer.Close();
        Notice(dlg, TrFormat(L"Casting failed: %ls", reply.message.empty() ? HexCode(reply.error).c_str() : reply.message.c_str()));
    } else {
        view.casting = reply.renderer;
        if (view.engine) view.engine->Pause(); // sound and picture now go through the device
        SetStatus(dlg, TrFormat(L"Casting to %ls.", reply.renderer.name.c_str()));
    }
    UpdateControls(dlg, view);
}

void ShowGenre(HWND dlg, const wchar_t* label) {
    const int show = label ? SW_SHOW : SW_HIDE;
    if (label) SetText(dlg, IDC_PLAYER_GENRE_LABEL, label);
    ShowWindow(GetDlgItem(dlg, IDC_PLAYER_GENRE_LABEL), show);
    ShowWindow(GetDlgItem(dlg, IDC_PLAYER_GENRE), show);
}

void ApplySource(HWND dlg, PlayerView& view, Source source) {
    if (source != view.source) StopRecording(view);
    StopUpdate(dlg, view);
    view.source = source;
    view.hint.clear();
    ++view.searchToken;
    ++view.channelToken;
    ++view.scanToken;
    if (view.scanCancel) view.scanCancel->store(true);
    view.scanCancel.reset();
    ++view.netToken;
    ++view.netScanToken;
    if (view.netCancel) view.netCancel->store(true);
    view.netCancel.reset();
    SendDlgItemMessageW(dlg, IDC_PLAYER_SOURCE, CB_SETCURSEL, static_cast<WPARAM>(source), 0);
    SetText(dlg, IDC_PLAYER_SEARCH, L"");
    KillTimer(dlg, kSearchTimer); // clearing the field has just armed it
    const HWND combo = GetDlgItem(dlg, IDC_PLAYER_GENRE);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    view.netShown.clear();
    SendDlgItemMessageW(dlg, IDC_PLAYER_STATIONS, LB_RESETCONTENT, 0, 0);
    view.rows.clear();
    std::wstring banner, note;
    ShowWindow(GetDlgItem(dlg, IDC_PLAYER_REMOVE), IsService(source) ? SW_HIDE : SW_SHOW);
    // TV lists filter as the text is typed, so Search goes away; the update sits next to the list or genre in the Radio and
    // TV sources.
    ShowWindow(GetDlgItem(dlg, IDC_PLAYER_FIND), source == Source::Tv ? SW_HIDE : SW_SHOW);
    ShowWindow(GetDlgItem(dlg, IDC_PLAYER_UPDATE), source == Source::Tv || source == Source::Radio ? SW_SHOW : SW_HIDE);
    SetButton(dlg, IDC_PLAYER_ENQUEUE, Tr(L"Queue"), L'\uECC8');
    switch (source) {
    case Source::Radio:
        ShowGenre(dlg, Tr(L"&Genre"));
        for (const auto& genre : kGenres) AddItem(dlg, IDC_PLAYER_GENRE, Tr(genre.label));
        SendMessageW(combo, CB_SETCURSEL, 0, 0);
        banner = Tr(L"Station name");
        SetButton(dlg, IDC_PLAYER_SAVE, Tr(L"Favorite"), L'\uE734');
        SetButton(dlg, IDC_PLAYER_REMOVE, Tr(L"Remove"), L'\uE74D');
        ShowUpdateButton(dlg, view);
        EnableWindow(GetDlgItem(dlg, IDC_PLAYER_UPDATE), TRUE);
        note = Tr(L"Station directory: radio-browser.info, a free community service. An update tests every stream.");
        ShowFavorites(dlg, view, false); // no network access before a user action
        break;
    case Source::Tv:
        ShowGenre(dlg, Tr(L"&List"));
        banner = Tr(L"Channel or group");
        SetButton(dlg, IDC_PLAYER_SAVE, Tr(L"Add list"), L'\uE710');
        SetButton(dlg, IDC_PLAYER_REMOVE, Tr(L"Remove list"), L'\uE74D');
        ShowUpdateButton(dlg, view);
        note = Tr(L"Free-TV and iptv-org channels, or your own M3U lists. An update tests every stream.");
        FillIptvCombo(dlg, view, -1);
        LoadChannels(dlg, view);
        break;
    case Source::YouTube:
    case Source::SoundCloud:
    case Source::Twitch: {
        const wchar_t* name = SourceName(source);
        if (source == Source::Twitch) {
            ShowGenre(dlg, Tr(L"&Type"));
            for (const auto* kind : kTwitchKinds) AddItem(dlg, IDC_PLAYER_GENRE, Tr(kind));
            SendMessageW(combo, CB_SETCURSEL, 0, 0);
        } else ShowGenre(dlg, nullptr);
        banner = TrFormat(L"Search %ls", name);
        SetButton(dlg, IDC_PLAYER_SAVE, Tr(L"Website"), L'\uE774');
        note = RunningPackaged() ? TrFormat(L"Official %ls player. Search requires your API key in Settings.", name)
                                 : TrFormat(L"Official %ls player; search with or without a key (Settings). Nothing is downloaded or recorded.", name);
        ShowIdleList(dlg, view);
        break;
    }
    case Source::Podcasts:
    case Source::Audius:
    case Source::Archive:
        ShowGenre(dlg, nullptr);
        banner = TrFormat(L"Search %ls", SourceName(source));
        SetButton(dlg, IDC_PLAYER_SAVE, Tr(L"Website"), L'\uE774');
        note = source == Source::Podcasts ? Tr(L"Apple Podcasts directory; each episode plays from its publisher's server.")
               : source == Source::Audius ? Tr(L"Audius: music shared by its artists, through the open Audius API.")
                                          : Tr(L"Internet Archive: a public library of recordings and videos; each item has its own rights.");
        ShowIdleList(dlg, view);
        break;
    case Source::Local:
        ShowGenre(dlg, Tr(L"&Place"));
        banner = Tr(L"File name");
        SetButton(dlg, IDC_PLAYER_SAVE, Tr(L"Refresh"), L'\uE72C');
        SetButton(dlg, IDC_PLAYER_REMOVE, Tr(L"Play all"), L'\uE768');
        note = TrFormat(L"Music and videos on this computer. System folders and files under %d KB are skipped.",
                        static_cast<int>(local::kMinBytes / 1024));
        FillPlaces(dlg, view, local::Places());
        if (view.localAt && GetTickCount64() - view.localAt < kLocalFreshMs) { // searched a moment ago: shown as it was
            RefreshRows(dlg, view);
            Notice(dlg, TrFormat(L"%d media files found.", static_cast<int>(view.localFiles.size())));
        } else ScanLocal(dlg, view);
        break;
    case Source::External:
        ShowGenre(dlg, Tr(L"&Drive"));
        banner = Tr(L"File name");
        SetButton(dlg, IDC_PLAYER_SAVE, Tr(L"Refresh"), L'\uE72C');
        SetButton(dlg, IDC_PLAYER_REMOVE, Tr(L"Play all"), L'\uE768');
        note = Tr(L"USB keys, memory cards and data discs; audio CDs are not supported.");
        view.drives.clear();
        RefreshDrives(dlg, view, true);
        break;
    case Source::Network:
        ShowGenre(dlg, Tr(L"&Server"));
        banner = Tr(L"Search in this folder");
        SetButton(dlg, IDC_PLAYER_SAVE, Tr(L"Add share"), L'\uE710');
        SetButton(dlg, IDC_PLAYER_REMOVE, Tr(L"Remove share"), L'\uE74D');
        LoadShares(view);
        DiscoverNetwork(dlg, view);
        if (const netmedia::Server* server = FindServer(view, view.netServer)) { // the page comes back where it was left
            FillServers(dlg, view);
            if (view.netTrail.empty()) OpenServer(dlg, view, static_cast<size_t>(server - view.netServers.data()));
            else ShowNetworkRows(dlg, view);
        } else ShowServers(dlg, view);
        note = NetworkNote(view);
        break;
    case Source::Queue:
        ShowGenre(dlg, nullptr);
        banner = Tr(L"Filter");
        SetButton(dlg, IDC_PLAYER_SAVE, Tr(L"Save…"), L'\uE74E');
        SetButton(dlg, IDC_PLAYER_REMOVE, Tr(L"Remove"), L'\uE74D');
        SetButton(dlg, IDC_PLAYER_ENQUEUE, Tr(L"Clear"), L'\uE894');
        note = Tr(L"Queued items play one after another; Save… writes an M3U8 playlist.");
        RefreshRows(dlg, view);
        break;
    }
    SendDlgItemMessageW(dlg, IDC_PLAYER_SEARCH, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(banner.c_str()));
    SetText(dlg, IDC_PLAYER_NOTE, note);
    UpdateControls(dlg, view);
    // Switching to SoundCloud, Twitch or Audius fills the list at once, as their sites do (trending tracks, live channels).
    if (IsService(source) && CanBrowse(dlg, view)) StartSearch(dlg, view, {});
}

void Find(HWND dlg, PlayerView& view) {
    switch (view.source) {
    case Source::Radio:
        StopUpdate(dlg, view); // a new search replaces the list: the update in progress would overwrite it
        FindStations(dlg, view);
        break;
    case Source::YouTube:
    case Source::SoundCloud:
    case Source::Twitch:
    case Source::Podcasts:
    case Source::Audius:
    case Source::Archive: SearchService(dlg, view); break;
    case Source::Network: FindNetwork(dlg, view); break;
    default:
        RefreshRows(dlg, view);
        if (view.rows.empty()) Notice(dlg, Tr(L"No result."));
        else Notice(dlg, TrFormat(L"%d results.", static_cast<int>(view.rows.size())));
        break;
    }
}

void SaveClicked(HWND dlg, PlayerView& view) {
    switch (view.source) {
    case Source::Radio: AddFavorite(dlg, view); break;
    case Source::Tv: AddIptvList(dlg, view); break;
    case Source::Local: ScanLocal(dlg, view); break;
    case Source::External: RefreshDrives(dlg, view, true); break;
    case Source::Network: AddShare(dlg, view); break;
    case Source::Queue: SaveQueue(dlg, view); break;
    default: OpenWebsite(dlg, view); break;
    }
}

void RemoveClicked(HWND dlg, PlayerView& view) {
    switch (view.source) {
    case Source::Radio: RemoveFavorite(dlg, view); break;
    case Source::Tv:
        if (!BuiltinListSelected(dlg, view)) RemoveIptvList(dlg, view);
        break;
    case Source::Local:
    case Source::External: PlayAll(dlg, view); break;
    case Source::Network: RemoveShare(dlg, view); break;
    case Source::Queue: RemoveQueued(dlg, view); break;
    default: break;
    }
}

void GenreChanged(HWND dlg, PlayerView& view) {
    switch (view.source) {
    case Source::Radio:
        StopUpdate(dlg, view);
        FindStations(dlg, view);
        break;
    case Source::Tv:
        StopUpdate(dlg, view);
        SaveListChoice(dlg, view);
        LoadChannels(dlg, view);
        UpdateControls(dlg, view);
        break;
    case Source::Twitch:
        if (!QueryText(dlg).empty() || CanBrowse(dlg, view)) SearchService(dlg, view);
        else ShowIdleList(dlg, view); // clips and videos need a channel name
        break;
    case Source::Local: ScanLocal(dlg, view); break;
    case Source::External: ScanDrive(dlg, view); break;
    case Source::Network: ServerChosen(dlg, view); break;
    default: break;
    }
}

void TogglePlay(HWND dlg, PlayerView& view) {
    if (view.casting) {
        StopCasting(view);
        Notice(dlg, Tr(L"Casting stopped."));
    }
    const std::wstring link = media::NormalizeLink(Text(dlg, IDC_PLAYER_URL));
    const bool same = link.empty() || link == view.current.url || link == view.requested ||
                      (!view.current.url.empty() && LocalPath(link) == view.current.url);
    if (view.engine && same) {
        if (Playing(view)) view.engine->Pause();
        else {
            if (view.engine->IsEnded()) view.engine->SetCurrentTime(0.0);
            view.engine->Play();
        }
        UpdateControls(dlg, view);
        return;
    }
    if (view.webActive && same) {
        const bool playing = Playing(view);
        if (!playing && !PlaceWebPlayer(dlg, view, view.webLink.service)) {
            Notice(dlg, Tr(L"The video window could not be opened."));
            return;
        }
        view.web->Command(playing ? L"pause" : L"play");
        UpdateOpaque(dlg, view);
        UpdateControls(dlg, view);
        return;
    }
    if (const Item* row = SelectedRow(dlg, view); row && (link.empty() || row->url == link)) PlaySelected(dlg, view);
    else PlayLink(dlg, view, link);
}

void Stop(HWND dlg, PlayerView& view) {
    ++view.playlistToken;
    view.context = Context::None;
    view.index = -1;
    view.entries.clear();
    ResetMedia(dlg, view);
    SetStatus(dlg, Tr(L"Stopped."));
    UpdateControls(dlg, view);
    if (view.source == Source::Queue) RefreshRows(dlg, view);
}

bool Focused(HWND dlg, int id) { return GetFocus() == GetDlgItem(dlg, id); }

bool Enter(HWND dlg, PlayerView& view) {
    if (Focused(dlg, IDC_PLAYER_URL)) PlayLink(dlg, view, Text(dlg, IDC_PLAYER_URL));
    else if (Focused(dlg, IDC_PLAYER_SEARCH)) Find(dlg, view);
    else if (Focused(dlg, IDC_PLAYER_STATIONS)) PlaySelected(dlg, view);
    else return false;
    return true;
}

void ShowVolume(HWND dlg, int volume) { SetText(dlg, IDC_PLAYER_VOLUME_VALUE, TrFormat(L"%d%%", volume)); }

void ToggleWindow(HWND dlg, PlayerView& view) {
    const HWND panel = Panel(dlg);
    view.compact = false;
    if (video::Window(panel)) {
        if (view.webActive && !online::FitsPanel(view.webLink.service, PanelViewport(panel), view.visible)) {
            const online::Viewport minimum = online::MinimumViewport(view.webLink.service);
            Notice(dlg, TrFormat(L"The %ls player needs a picture of at least %d × %d: it stays in the video window.",
                                 online::ServiceName(view.webLink.service), minimum.width, minimum.height));
            return;
        }
        video::Attach(panel);
    } else video::Detach(panel);
    UpdateOpaque(dlg, view);
    UpdateControls(dlg, view);
}

// Web player whose picture can no longer show: pause it, or stop it if not started (the page would autoplay later).
void HoldWebPlayer(HWND dlg, PlayerView& view, const std::wstring& reason) {
    if (view.webState.state == L"playing" || view.webState.state == L"buffering") view.web->Command(L"pause");
    else Stop(dlg, view);
    Notice(dlg, reason);
}

// Player page shown or hidden: a playing online video moves to an overlay window and returns to the panel with the page.
void PageShown(HWND dlg, PlayerView& view, bool visible) {
    view.visible = visible;
    const HWND panel = Panel(dlg);
    if (visible && view.compact) {
        view.compact = false;
        if (video::Window(panel) && !video::FullScreen(panel) &&
            (!view.webActive || online::FitsPanel(view.webLink.service, PanelViewport(panel), true)))
            video::Attach(panel);
    } else if (!visible && WebSounding(view) && IsWindowVisible(GetAncestor(dlg, GA_ROOT)) &&
               !PlaceWebPlayer(dlg, view, view.webLink.service)) {
        HoldWebPlayer(dlg, view, Tr(L"Paused: online videos play only while their picture is shown."));
    }
    UpdateOpaque(dlg, view);
    UpdateControls(dlg, view);
}

// The studio went to the tray: sound goes on, but an online video plays only while its picture is shown.
void StudioHidden(HWND dlg, PlayerView& view) {
    if (WebSounding(view)) HoldWebPlayer(dlg, view, Tr(L"Paused: online videos play only while their picture is shown."));
}

void PanelNotified(HWND dlg, PlayerView& view, WORD code) {
    const HWND panel = Panel(dlg);
    switch (code) {
    case video::kLayoutChanged:
        FitVideo(dlg, view, true);
        if (view.web && view.webActive) view.web->Fit();
        break;
    case video::kDoubleClicked:
        if (video::Picture(panel)) video::SetFullScreen(panel, !video::FullScreen(panel));
        break;
    case video::kWindowClosed:
        view.compact = false;
        if (WebSounding(view) && !online::FitsPanel(view.webLink.service, PanelViewport(panel), view.visible)) {
            const online::Viewport minimum = online::MinimumViewport(view.webLink.service);
            HoldWebPlayer(dlg, view,
                          view.visible ? TrFormat(L"Paused: the %ls player needs a picture of at least %d × %d. Detach the video to resume.",
                                                  online::ServiceName(view.webLink.service), minimum.width, minimum.height)
                                       : Tr(L"Paused: online videos play only while their picture is shown."));
        }
        UpdateOpaque(dlg, view);
        UpdateControls(dlg, view);
        break;
    default:
        break;
    }
}

void Destroy(HWND dlg, PlayerView* view) {
    view->closing = true;
    video::Attach(Panel(dlg));
    ResetMedia(dlg, *view);
    if (view->recording) RecordingDone(dlg, *view);
    if (view->web) view->web->Close();
    if (view->scanCancel) view->scanCancel->store(true);
    if (view->netCancel) view->netCancel->store(true);
    if (view->update) view->update->progress.cancel = true;
    view->dxgi.Reset();
    if (view->mfStarted) MFShutdown();
    SaveVolume(*view);
    delete view;
    SetWindowLongPtrW(dlg, DWLP_USER, 0);
}

// The box of the genre or list is narrow (the Update button sits beside it): its drop-down list is as wide as its longest
// item, without leaving the screen.
void FitDropDown(HWND combo) {
    HDC dc = GetDC(combo);
    if (!dc) return;
    const auto font = reinterpret_cast<HFONT>(SendMessageW(combo, WM_GETFONT, 0, 0));
    const HGDIOBJ previous = font ? SelectObject(dc, font) : nullptr;
    const int count = static_cast<int>(SendMessageW(combo, CB_GETCOUNT, 0, 0));
    int widest = 0;
    for (int i = 0; i < count; ++i) {
        const LRESULT length = SendMessageW(combo, CB_GETLBTEXTLEN, static_cast<WPARAM>(i), 0);
        if (length == CB_ERR || length <= 0 || length > 512) continue;
        std::wstring text(static_cast<size_t>(length) + 1, L'\0');
        SendMessageW(combo, CB_GETLBTEXT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(text.data()));
        SIZE size{};
        if (GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(length), &size)) widest = std::max(widest, static_cast<int>(size.cx));
    }
    if (previous) SelectObject(dc, previous);
    ReleaseDC(combo, dc);
    const UINT dpi = GetDpiForWindow(combo);
    RECT box{};
    GetWindowRect(combo, &box);
    const HMONITOR monitor = MonitorFromWindow(combo, MONITOR_DEFAULTTONEAREST);
    MONITORINFO screen{sizeof(screen)};
    const int room = GetMonitorInfoW(monitor, &screen) ? screen.rcWork.right - screen.rcWork.left : widest;
    const int wanted = widest + GetSystemMetricsForDpi(SM_CXVSCROLL, dpi) + 2 * GetSystemMetricsForDpi(SM_CXEDGE, dpi) + MulDiv(8, static_cast<int>(dpi), 96);
    SendMessageW(combo, CB_SETDROPPEDWIDTH, static_cast<WPARAM>(std::min(std::max(wanted, static_cast<int>(box.right - box.left)), room)), 0);
}

HRESULT PickDestination(HWND dlg, const std::wstring& link, bool convert, std::filesystem::path& destination) {
    ComPtr<IFileSaveDialog> picker;
    HRESULT hr = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker));
    if (FAILED(hr)) return hr;
    // Let Windows remember separate destination directories for the two commands.
    static constexpr GUID convertDialog{0xd67b1028, 0x7514, 0x4d17, {0xb0, 0xc4, 0x35, 0x15, 0x7c, 0x6f, 0xa2, 0xd2}};
    static constexpr GUID downloadDialog{0xf5350161, 0x17e9, 0x4d37, {0x90, 0x40, 0xe8, 0x36, 0x55, 0xf1, 0x9e, 0x11}};
    hr = picker->SetClientGuid(convert ? convertDialog : downloadDialog);
    if (FAILED(hr)) return hr;
    const auto& formatsOut = download::kFormats;
    std::wstring ext = std::filesystem::path(link.substr(0, link.find_first_of(L"?#"))).extension().wstring();
    if (!formats::IsMediaFile(L"file" + ext)) ext.clear();
    const auto mask = ext.empty() ? L"*.*" : L"*" + ext;
    const COMDLG_FILTERSPEC original{Tr(L"Original format"), mask.c_str()};
    if (convert) {
        PlaybackPreferences prefs;
        if (const LSTATUS status = ReadPlaybackPreferences(prefs)) return HRESULT_FROM_WIN32(status);
        if (prefs.conversionFormat >= std::size(formatsOut)) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        hr = picker->SetFileTypes(static_cast<UINT>(std::size(formatsOut)), formatsOut);
        if (SUCCEEDED(hr)) hr = picker->SetFileTypeIndex(prefs.conversionFormat + 1);
        if (SUCCEEDED(hr)) hr = picker->SetDefaultExtension(formatsOut[prefs.conversionFormat].pszSpec + 2);
    } else {
        hr = picker->SetFileTypes(1, &original);
        if (SUCCEEDED(hr) && !ext.empty()) hr = picker->SetDefaultExtension(ext.c_str() + 1);
    }
    const auto name = download::SafeFileName(media::LinkTitle(link)) + (convert ? L" - Maximus" : ext);
    if (SUCCEEDED(hr)) hr = picker->SetFileName(name.c_str());
    DWORD options = 0;
    if (SUCCEEDED(hr)) hr = picker->GetOptions(&options);
    if (SUCCEEDED(hr)) hr = picker->SetOptions((options | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOREADONLYRETURN) & ~FOS_OVERWRITEPROMPT);
    if (SUCCEEDED(hr)) hr = picker->Show(GetAncestor(dlg, GA_ROOT));
    ComPtr<IShellItem> item;
    if (SUCCEEDED(hr)) hr = picker->GetResult(&item);
    PWSTR path = nullptr;
    if (SUCCEEDED(hr)) hr = item->GetDisplayName(SIGDN_FILESYSPATH, &path);
    if (FAILED(hr)) return hr;
    destination = path;
    CoTaskMemFree(path);
    if (convert) {
        UINT index = 0;
        hr = picker->GetFileTypeIndex(&index);
        if (FAILED(hr)) return hr;
        if (!index || index > std::size(formatsOut)) return E_INVALIDARG;
        destination.replace_extension(formatsOut[index - 1].pszSpec + 1);
    } else if (!ext.empty() && _wcsicmp(ext.c_str(), destination.extension().c_str())) return E_INVALIDARG;
    return formats::IsMediaFile(destination) ? S_OK : E_INVALIDARG;
}

void ExportMedia(HWND dlg, const PlayerView& view, bool convert) {
    auto link = media::NormalizeLink(Text(dlg, IDC_PLAYER_URL));
    if (link.empty()) link = view.current.url;
    const auto local = media::LocalPath(link);
    if (convert && (local.empty() || !formats::IsMediaFile(local))) {
        SetStatus(dlg, Tr(L"Select a local audio or video file to convert."));
        return;
    }
    const Item* selected = SelectedRow(dlg, view);
    const bool live = (selected && selected->url == link && selected->live) ||
                      (view.current.url == link && (view.current.live || EngineLive(view)));
    if (!convert && (live || !download::DirectLink(link))) {
        SetStatus(dlg, Tr(L"Enter a direct audio or video file URL, not a playlist or service page."));
        return;
    }
    std::filesystem::path destination;
    HRESULT hr = PickDestination(dlg, link, convert, destination);
    const auto title = convert ? Tr(L"Convert") : Tr(L"Download");
    if (SUCCEEDED(hr)) {
        hr = RunTransfer(GetAncestor(dlg, GA_ROOT), title, [&](net::TransferProgress& progress) {
            return convert ? download::Convert(local, destination, progress) : download::Save(link, destination, progress);
        });
    }
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return;
    if (hr == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS) || hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
        SetStatus(dlg, Tr(L"File already exists. Choose a new name."));
    else if (hr == E_INVALIDARG) SetStatus(dlg, Tr(L"Choose a supported media extension. Downloads keep the original format."));
    else if (FAILED(hr)) SetStatus(dlg, TrFormat(L"%ls: Windows error 0x%08lX.", title, static_cast<unsigned long>(hr)));
    else SetStatus(dlg, TrFormat(L"Saved: %ls", destination.c_str()));
}

INT_PTR Command(HWND dlg, PlayerView& view, int id, int code) {
    if (id == IDOK) {
        if (!Enter(dlg, view)) SendMessageW(GetParent(dlg), WM_COMMAND, IDOK, 0);
        return TRUE;
    }
    if (id == IDC_PLAYER_VIDEO) {
        PanelNotified(dlg, view, static_cast<WORD>(code));
        return TRUE;
    }
    if (id == IDC_PLAYER_SOURCE && code == CBN_SELCHANGE) {
        const int index = Selected(dlg, IDC_PLAYER_SOURCE);
        if (index >= 0 && index < static_cast<int>(std::size(kSources))) ApplySource(dlg, view, static_cast<Source>(index));
        return TRUE;
    }
    if (id == IDC_PLAYER_GENRE && code == CBN_DROPDOWN) {
        FitDropDown(GetDlgItem(dlg, IDC_PLAYER_GENRE));
        return TRUE;
    }
    if (id == IDC_PLAYER_GENRE && code == CBN_SELCHANGE) {
        GenreChanged(dlg, view);
        return TRUE;
    }
    if (id == IDC_PLAYER_SEARCH && code == EN_CHANGE) {
        if (IsService(view.source)) SetTimer(dlg, kSearchTimer, online::kTypedDelayMs, nullptr); // restarts the delay
        else if (view.source == Source::Tv || view.source == Source::Local || view.source == Source::External || view.source == Source::Queue)
            RefreshRows(dlg, view);
        else if (view.source == Source::Radio && view.favorites) ShowFavorites(dlg, view, false);
        return TRUE;
    }
    if (id == IDC_PLAYER_STATIONS) {
        if (code == LBN_SELCHANGE) {
            if (const Item* row = SelectedRow(dlg, view)) SetText(dlg, IDC_PLAYER_URL, row->url);
            else SendDlgItemMessageW(dlg, IDC_PLAYER_STATIONS, LB_SETCURSEL, static_cast<WPARAM>(-1), 0); // a message, not an item
            UpdateControls(dlg, view);
        } else if (code == LBN_DBLCLK) PlaySelected(dlg, view);
        return TRUE;
    }
    if (code != BN_CLICKED) return FALSE;
    switch (id) {
    case IDC_PLAYER_FIND: Find(dlg, view); break;
    case IDC_PLAYER_UPDATE: UpdateList(dlg, view); break;
    case IDC_PLAYER_SAVE: SaveClicked(dlg, view); break;
    case IDC_PLAYER_REMOVE: RemoveClicked(dlg, view); break;
    case IDC_PLAYER_ENQUEUE:
        if (view.source == Source::Queue) ClearQueue(dlg, view);
        else Enqueue(dlg, view);
        break;
    case IDC_PLAYER_OPEN: OpenFiles(dlg, view); break;
    case IDC_PLAYER_TEST_LINK: TestLink(dlg, view); break;
    case IDC_PLAYER_PLAY: TogglePlay(dlg, view); break;
    case IDC_PLAYER_STOP: Stop(dlg, view); break;
    case IDC_PLAYER_RECORD: ToggleRecording(dlg, view); break;
    case IDC_PLAYER_PREVIOUS: Skip(dlg, view, -1); break;
    case IDC_PLAYER_NEXT: Skip(dlg, view, 1); break;
    case IDC_PLAYER_SUBTITLES: SubtitlesMenu(dlg, view); break;
    case IDC_PLAYER_CAST: DiscoverDevices(dlg, view); break;
    case IDC_PLAYER_DETACH: ToggleWindow(dlg, view); break;
    case IDC_PLAYER_FULLSCREEN: PanelNotified(dlg, view, video::kDoubleClicked); break;
    case IDC_PLAYER_DOWNLOAD: ExportMedia(dlg, view, false); break;
    case IDC_PLAYER_CONVERT: ExportMedia(dlg, view, true); break;
    case IDC_PLAYER_BROWSER: {
        std::wstring link = media::NormalizeLink(Text(dlg, IDC_PLAYER_URL));
        if (link.empty()) link = view.current.url;
        const online::ServiceLink service = online::ParseServiceLink(link);
        OpenInBrowser(dlg, service.service != online::Service::None && !service.page.empty() ? service.page : link);
        break;
    }
    default:
        return FALSE;
    }
    return TRUE;
}
} // namespace

INT_PTR CALLBACK PlayerProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_INITDIALOG: {
        auto* view = new (std::nothrow) PlayerView();
        if (!view) return FALSE;
        // Set first: the video panel notifies during WM_INITDIALOG.
        SetWindowLongPtrW(dlg, DWLP_USER, reinterpret_cast<LONG_PTR>(view));
        view->visible = IsWindowVisible(dlg) != FALSE;
        view->volume = view->savedVolume = ReadVolume();
        for (const auto* source : kSources) AddItem(dlg, IDC_PLAYER_SOURCE, Tr(source));
        SendDlgItemMessageW(dlg, IDC_PLAYER_SEARCH, EM_SETLIMITTEXT, 100, 0);
        SendDlgItemMessageW(dlg, IDC_PLAYER_URL, EM_SETLIMITTEXT, 2048, 0);
        SetupSlider(dlg, IDC_PLAYER_VOLUME, 0, 100, 10);
        SendDlgItemMessageW(dlg, IDC_PLAYER_VOLUME, TBM_SETPOS, TRUE, view->volume);
        ShowVolume(dlg, view->volume);
        SetupSlider(dlg, IDC_PLAYER_POSITION, 0, kPositionRange, kPositionRange / 20);
        SetGlyph(dlg, IDC_PLAYER_PREVIOUS, L'\uE892');
        SetGlyph(dlg, IDC_PLAYER_NEXT, L'\uE893');
        SetGlyph(dlg, IDC_PLAYER_SUBTITLES, L'\uE7F0');
        SetGlyph(dlg, IDC_PLAYER_CAST, L'\uEC15');
        ResetMedia(dlg, *view);
        ApplySource(dlg, *view, Source::Radio);
        SetStatus(dlg, Tr(L"Paste a radio, stream or video link, open a file, or pick a station."));
        UpdateControls(dlg, *view);
        layout::Install(dlg, IDD_PLAYER);
        return TRUE;
    }
    case WM_DESTROY:
        if (auto* view = ViewOf(dlg)) Destroy(dlg, view);
        return FALSE;
    case WM_APP_RECORD_DONE:
        if (auto* view = ViewOf(dlg); view && reinterpret_cast<LPARAM>(view->recording.get()) == lParam)
            RecordingDone(dlg, *view);
        return TRUE;
    case WM_WINDOWPOSCHANGED:
        if (auto* view = ViewOf(dlg)) {
            const auto* position = reinterpret_cast<const WINDOWPOS*>(lParam);
            if (position->flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW)) PageShown(dlg, *view, (position->flags & SWP_SHOWWINDOW) != 0);
        }
        return FALSE;
    case WM_TIMER:
        if (auto* view = ViewOf(dlg)) {
            if (wParam == kPlayerTimer) Tick(dlg, *view);
            else if (wParam == kDrivesTimer) {
                KillTimer(dlg, kDrivesTimer);
                if (view->source == Source::External) RefreshDrives(dlg, *view, false);
                else if (view->source == Source::Local) RefreshPlaces(dlg, *view);
            } else if (wParam == kSearchTimer) {
                KillTimer(dlg, kSearchTimer);
                TypedSearch(dlg, *view);
            } else return FALSE;
        }
        return TRUE;
    case WM_APP_REFRESH:
        if (auto* view = ViewOf(dlg)) {
            Tick(dlg, *view);
            UpdateControls(dlg, *view);
        }
        return TRUE;
    case WM_APP_STUDIO_HIDDEN:
        if (auto* view = ViewOf(dlg)) StudioHidden(dlg, *view);
        return TRUE;
    case WM_APP_PLAYER_EVENT:
        if (auto* view = ViewOf(dlg); view && view->generation == lParam) EngineEvent(dlg, *view, static_cast<DWORD>(wParam));
        return TRUE;
    case WM_APP_WEB:
        if (auto* view = ViewOf(dlg)) WebEvents(dlg, *view);
        return TRUE;
    case WM_APP_STATIONS: {
        std::unique_ptr<StationsResult> result(reinterpret_cast<StationsResult*>(lParam));
        auto* view = ViewOf(dlg);
        if (!view || !result || result->token != view->searchToken || view->source != Source::Radio) return TRUE;
        if (FAILED(result->error)) {
            Notice(dlg, TrFormat(L"Station directory unavailable (0x%08lX).", static_cast<unsigned long>(result->error)));
            return TRUE;
        }
        view->server = result->server;
        view->stations = std::move(result->stations);
        RefreshRows(dlg, *view);
        if (view->stations.empty()) Notice(dlg, Tr(L"No station found."));
        else Notice(dlg, TrFormat(L"%d stations found.", static_cast<int>(view->stations.size())));
        return TRUE;
    }
    case WM_APP_PLAYLIST: {
        std::unique_ptr<PlaylistResult> result(reinterpret_cast<PlaylistResult*>(lParam));
        auto* view = ViewOf(dlg);
        if (!view || !result || result->token != view->playlistToken) return TRUE;
        if (FAILED(result->error)) {
            SetStatus(dlg, PlaylistError(result->error));
            UpdateControls(dlg, *view);
        } else PlayParsedList(dlg, *view, std::move(result->playlist), result->item);
        return TRUE;
    }
    case WM_APP_LINK_TEST: {
        std::unique_ptr<LinkTest> result(reinterpret_cast<LinkTest*>(lParam));
        auto* view = ViewOf(dlg);
        if (!view || !result) return TRUE;
        view->testingLink = false;
        EnableWindow(GetDlgItem(dlg, IDC_PLAYER_TEST_LINK), TRUE);
        if (media::NormalizeLink(Text(dlg, IDC_PLAYER_URL)) != result->link) return TRUE;
        if (result->status && (result->status < 200 || result->status >= 300))
            Notice(dlg, TrFormat(L"Link unavailable (HTTP %lu).", result->status));
        else if (FAILED(result->error))
            Notice(dlg, TrFormat(L"Link test failed (0x%08lX).", static_cast<unsigned long>(result->error)));
        else if (result->status) Notice(dlg, TrFormat(L"HTTP %lu: link responds now. Playback is not guaranteed.", result->status));
        else Notice(dlg, Tr(L"The file is readable. Playback depends on its format."));
        return TRUE;
    }
    case WM_APP_SEARCH: {
        std::unique_ptr<SearchReply> reply(reinterpret_cast<SearchReply*>(lParam));
        if (auto* view = ViewOf(dlg); view && reply && reply->token == view->searchToken) SearchDone(dlg, *view, *reply);
        return TRUE;
    }
    case WM_APP_CHANNELS: {
        std::unique_ptr<ChannelsResult> result(reinterpret_cast<ChannelsResult*>(lParam));
        if (auto* view = ViewOf(dlg); view && result && result->token == view->channelToken && view->source == Source::Tv)
            ChannelsDone(dlg, *view, *result);
        return TRUE;
    }
    case WM_APP_IPTV_PROGRESS:
        if (auto* view = ViewOf(dlg); view && view->update && wParam == view->updateToken) UpdateProgressed(dlg, *view);
        return TRUE;
    case WM_APP_IPTV_UPDATE: {
        std::unique_ptr<ListUpdate> reply(reinterpret_cast<ListUpdate*>(lParam));
        if (auto* view = ViewOf(dlg); view && reply && view->update && reply->token == view->updateToken) UpdateDone(dlg, *view, *reply);
        return TRUE;
    }
    case WM_APP_RADIO_UPDATE: {
        std::unique_ptr<RadioUpdate> reply(reinterpret_cast<RadioUpdate*>(lParam));
        if (auto* view = ViewOf(dlg); view && reply && view->update && reply->token == view->updateToken && view->source == Source::Radio)
            RadioUpdateDone(dlg, *view, *reply);
        return TRUE;
    }
    case WM_APP_SCAN: {
        std::unique_ptr<ScanReply> reply(reinterpret_cast<ScanReply*>(lParam));
        auto* view = ViewOf(dlg);
        if (!view || !reply || reply->token != view->scanToken || view->source != Source::External) return TRUE;
        view->scanCancel.reset();
        view->files = std::move(reply->result.files);
        RefreshRows(dlg, *view);
        Notice(dlg, TrFormat(L"%d media files found.", static_cast<int>(view->files.size())));
        return TRUE;
    }
    case WM_APP_LOCAL: {
        std::unique_ptr<LocalBatch> batch(reinterpret_cast<LocalBatch*>(lParam));
        if (auto* view = ViewOf(dlg); view && batch && batch->token == view->scanToken && view->source == Source::Local)
            LocalFound(dlg, *view, *batch);
        return TRUE;
    }
    case WM_APP_CAST: {
        std::unique_ptr<CastReply> reply(reinterpret_cast<CastReply*>(lParam));
        if (auto* view = ViewOf(dlg); view && reply) CastDone(dlg, *view, *reply);
        return TRUE;
    }
    case WM_APP_NETWORK: {
        std::unique_ptr<NetworkReply> reply(reinterpret_cast<NetworkReply*>(lParam));
        if (auto* view = ViewOf(dlg); view && reply && view->source == Source::Network) NetworkDone(dlg, *view, *reply);
        return TRUE;
    }
    case WM_APP_MEDIA_CHANGED:
        SetTimer(dlg, kDrivesTimer, kDrivesDelayMs, nullptr);
        return TRUE;
    case WM_APP_PAGE_ENTER:
        if (auto* view = ViewOf(dlg); view && Enter(dlg, *view)) {
            SetWindowLongPtrW(dlg, DWLP_MSGRESULT, 1);
            return TRUE;
        }
        return FALSE;
    case WM_HSCROLL: {
        auto* view = ViewOf(dlg);
        if (!view) return FALSE;
        const int id = SliderOf(lParam);
        const int code = LOWORD(wParam);
        if (id == IDC_PLAYER_VOLUME) {
            view->volume = SliderPos(dlg, IDC_PLAYER_VOLUME);
            ShowVolume(dlg, view->volume);
            if (view->engine) view->engine->SetVolume(view->volume / 100.0);
            else if (view->web && view->webActive) view->web->Command(L"volume", view->volume);
            if (code == TB_ENDTRACK) SaveVolume(*view);
            return TRUE;
        }
        if (id != IDC_PLAYER_POSITION) return FALSE;
        if (code == TB_THUMBTRACK) {
            view->seeking = true;
            const double duration = CurrentDuration(*view);
            ShowTime(dlg, SliderPos(dlg, IDC_PLAYER_POSITION) * duration / kPositionRange, duration, false);
        } else if (code == TB_ENDTRACK) view->seeking = false;
        else Seek(dlg, *view);
        return TRUE;
    }
    case WM_COMMAND:
        if (auto* view = ViewOf(dlg)) return Command(dlg, *view, LOWORD(wParam), HIWORD(wParam));
        return FALSE;
    case WM_CONTEXTMENU:
        if (auto* view = ViewOf(dlg); view && ContextMenu(dlg, *view, reinterpret_cast<HWND>(wParam), lParam)) return TRUE;
        return FALSE;
    default:
        return FALSE;
    }
}
} // namespace maximus_studio::pages
