// Implementation of the radio list update declared in RadioUpdate.h: queries the Radio Browser directory (with server
// fallback), probes every candidate stream from this computer and builds the cleaned or refreshed station list.
// Everything here is synchronous and blocking (network plus link tests), so callers run it on a worker thread and
// use the cancel flag in iptv::UpdateProgress to stop it; `changed` is invoked from the probe threads.
#include "RadioUpdate.h"

#include "UnicodeText.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace maximus_studio::radio {
namespace {

constexpr size_t kServerTries = 3;   // servers tried after the one that answered last
constexpr size_t kUuidBatch = 40;    // stations asked by uuid in one request
constexpr size_t kNameSearches = 60; // stations looked up by name in one refresh
constexpr size_t kReplacements = 6;  // links tested for one station that moved

// Wraps an HTTP status code as an HRESULT so it can travel through the same error path as transport failures.
HRESULT HttpError(DWORD status) { return MAKE_HRESULT(SEVERITY_ERROR, FACILITY_HTTP, status); }

bool Stopped(const std::atomic<bool>* cancel) { return cancel && cancel->load(); }

// Comparison key for names and ids: Unicode NFC, lower case.
std::wstring Key(const std::wstring& text) { return text::Lower(text::Nfc(text)); }

} // namespace

Directory::Directory(std::vector<std::wstring> servers, std::wstring preferred)
    : servers_(std::move(servers)), resolved_(!servers_.empty()), answered_(std::move(preferred)) {}

// Tries the server that answered last, then up to kServerTries others; returns the last error if none answers.
// Cancellation is checked before every attempt, never in the middle of one.
HRESULT Directory::Get(std::wstring_view path, size_t limit, std::vector<media::Station>& stations, const std::atomic<bool>* cancel) {
    stations.clear();
    HRESULT last = HRESULT_FROM_WIN32(ERROR_HOST_UNREACHABLE);
    // One attempt on one server: HTTP 200 plus parseable JSON counts as an answer and is remembered as preferred.
    const auto attempt = [&](const std::wstring& server) {
        net::HttpResult http;
        HRESULT hr = net::HttpGet(L"https://" + server + std::wstring(path), http);
        if (SUCCEEDED(hr) && http.status != 200) hr = HttpError(http.status);
        net::JsonValue json;
        if (SUCCEEDED(hr) && !net::ParseJson(http.body, json)) hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        last = hr;
        if (FAILED(hr)) return false;
        stations = media::ParseStations(json, limit);
        answered_ = server;
        return true;
    };
    const std::wstring preferred = answered_;
    if (!preferred.empty()) {
        if (Stopped(cancel)) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        if (attempt(preferred)) return S_OK;
        answered_.clear(); // do not insist on a server that just failed
    }
    if (!resolved_) {
        servers_ = media::RadioBrowserServers();
        resolved_ = true;
    }
    size_t tries = 0;
    for (const std::wstring& server : servers_) {
        if (server == preferred) continue;
        if (Stopped(cancel)) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        if (attempt(server)) return S_OK;
        if (++tries == kServerTries) break;
    }
    return last;
}

// Identity of a station for de-duplication: its normalized name, or for a nameless one a marker plus its link key.
// The leading control character cannot occur in a real name, so the two kinds never collide.
std::wstring StationKey(const media::Station& station) {
    std::wstring key = iptv::ChannelKey(station.name);
    if (key.empty()) key = L"\x1" + iptv::LinkKey(station.url); // nameless: only the same link is the same station
    return key;
}

// Directory search: fetch candidates, probe all their links, drop the dead ones and the duplicates.
Result Search(const std::wstring& path, size_t limit, Directory& directory, iptv::UpdateProgress& progress,
              const std::function<void()>& changed) {
    Result result;
    std::vector<media::Station> found;
    result.error = directory.Get(path, limit, found, &progress.cancel);
    result.server = directory.Server();
    if (FAILED(result.error)) {
        result.cancelled = progress.cancel;
        return result;
    }
    result.tested = found.size();
    progress.total = found.size();
    if (changed) changed();

    std::vector<std::wstring> links;
    links.reserve(found.size());
    for (const media::Station& station : found) links.push_back(station.url);
    const std::vector<iptv::Verdict> verdicts = iptv::ProbeLinks(links, progress, changed);
    if (progress.cancel) {
        result.cancelled = true;
        return result;
    }

    // The directory lists a radio once per stream: the first that answers (the most listened) stands for the others.
    std::unordered_set<std::wstring> seen;
    for (size_t i = 0; i < found.size(); ++i) {
        if (verdicts[i] == iptv::Verdict::Dead) {
            ++result.dead;
            continue;
        }
        if (!seen.insert(StationKey(found[i]) + L'\n' + Key(found[i].country)).second) {
            ++result.duplicates;
            continue;
        }
        result.stations.push_back(std::move(found[i]));
    }
    return result;
}

// Re-checks a saved list in four phases: (1) probe every saved link, (2) for dead ones look the station up again in
// the directory (by uuid in batches, then by name, within the kNameSearches budget), (3) probe those replacement
// links, (4) assemble the result in the original order, swapping links that moved and flagging stations that are lost.
Result Refresh(const std::vector<media::Station>& saved, Directory& directory, iptv::UpdateProgress& progress,
               const std::function<void()>& changed) {
    Result result;
    const size_t count = saved.size();
    progress.total = count;
    if (changed) changed();
    std::vector<std::wstring> links;
    links.reserve(count);
    for (const media::Station& station : saved) links.push_back(station.url);
    std::vector<iptv::Verdict> verdicts = iptv::ProbeLinks(links, progress, changed);
    result.tested = count;
    if (progress.cancel) {
        result.cancelled = true;
        return result;
    }
    // A link nobody can test (rtsp, mms: the player may open them, no test here can) is neither dead nor alive: left as it is.
    for (size_t i = 0; i < count; ++i) {
        const media::LinkKind kind = media::ClassifyLink(saved[i].url);
        if (kind == media::LinkKind::Empty || kind == media::LinkKind::Unsupported ||
            ((kind == media::LinkKind::Stream || kind == media::LinkKind::Playlist) && !media::IsWebLink(saved[i].url)))
            verdicts[i] = iptv::Verdict::File;
    }

    // Indexes into saved of the stations whose link did not answer.
    std::vector<size_t> dead;
    for (size_t i = 0; i < count; ++i)
        if (verdicts[i] == iptv::Verdict::Dead) dead.push_back(i);

    // Other links of the stations that do not answer. First by uuid: the directory keeps the stream a station moved to.
    // candidates[i]: up to kReplacements other links known for dead station i (never its current link).
    std::vector<std::vector<media::Station>> candidates(count);
    const auto add = [&](size_t index, const media::Station& found) {
        auto& list = candidates[index];
        const std::wstring key = iptv::LinkKey(found.url);
        if (key == iptv::LinkKey(saved[index].url) || list.size() >= kReplacements) return;
        if (std::none_of(list.begin(), list.end(), [&](const media::Station& other) { return iptv::LinkKey(other.url) == key; }))
            list.push_back(found);
    };
    std::vector<std::wstring> uuids;
    for (const size_t index : dead)
        if (!saved[index].uuid.empty() && std::find(uuids.begin(), uuids.end(), saved[index].uuid) == uuids.end()) uuids.push_back(saved[index].uuid);
    std::unordered_map<std::wstring, media::Station> known;
    for (size_t first = 0; first < uuids.size() && !progress.cancel; first += kUuidBatch) {
        const size_t last = std::min(uuids.size(), first + kUuidBatch);
        std::wstring path = L"/json/stations/byuuid?uuids=";
        for (size_t i = first; i < last; ++i) path += (i > first ? L"," : L"") + net::UrlEncode(uuids[i]);
        std::vector<media::Station> records;
        if (const HRESULT hr = directory.Get(path, last - first, records, &progress.cancel); FAILED(hr)) {
            if (SUCCEEDED(result.error)) result.error = hr;
            break;
        }
        for (media::Station& record : records) known.emplace(Key(record.uuid), std::move(record));
    }
    for (const size_t index : dead)
        if (const auto record = known.find(Key(saved[index].uuid)); !saved[index].uuid.empty() && record != known.end()) add(index, record->second);

    // Then by name: the same station, under the same name, with the link it has now.
    size_t searches = 0;
    for (const size_t index : dead) {
        if (progress.cancel || searches >= kNameSearches) break;
        if (!candidates[index].empty() || saved[index].name.empty()) continue;
        const std::wstring wanted = StationKey(saved[index]);
        ++searches;
        for (const std::wstring& path : {L"/json/stations/search?name=" + net::UrlEncode(saved[index].name) +
                                             L"&name_exact=true&hidebroken=true&order=clickcount&reverse=true&limit=8",
                                         media::StationsPath(L"", L"", saved[index].name, 12)}) {
            std::vector<media::Station> found;
            if (const HRESULT hr = directory.Get(path, 12, found, &progress.cancel); FAILED(hr)) {
                if (SUCCEEDED(result.error)) result.error = hr; // a failed lookup proves nothing about the station
                break;
            }
            for (const media::Station& station : found)
                if (StationKey(station) == wanted) add(index, station);
            if (!candidates[index].empty()) break;
        }
    }
    result.server = directory.Server();
    if (progress.cancel) {
        result.cancelled = true;
        return result;
    }

    // Third phase: test every replacement link. origin maps each tested URL back to its (station, candidate) pair.
    std::vector<std::wstring> urls;
    std::vector<std::pair<size_t, size_t>> origin; // station, candidate
    for (const size_t index : dead)
        for (size_t k = 0; k < candidates[index].size(); ++k) {
            urls.push_back(candidates[index][k].url);
            origin.emplace_back(index, k);
        }
    progress.total += urls.size();
    if (changed) changed();
    const std::vector<iptv::Verdict> others = iptv::ProbeLinks(urls, progress, changed);
    result.tested += urls.size();
    if (progress.cancel) {
        result.cancelled = true;
        return result;
    }
    std::vector<const media::Station*> moved(count, nullptr); // the first replacement that answers, in the directory's order
    for (size_t i = 0; i < origin.size(); ++i)
        if (others[i] != iptv::Verdict::Dead && !moved[origin[i].first]) moved[origin[i].first] = &candidates[origin[i].first][origin[i].second];

    std::unordered_set<std::wstring> seenLinks, seenUuids;
    for (size_t i = 0; i < count; ++i) {
        media::Station station = saved[i];
        const bool unreachable = verdicts[i] == iptv::Verdict::Dead;
        if (unreachable && moved[i]) {
            station.url = moved[i]->url;
            if (station.uuid.empty()) station.uuid = moved[i]->uuid;
        }
        const bool again = !seenLinks.insert(iptv::LinkKey(station.url)).second;
        const bool same = !station.uuid.empty() && !seenUuids.insert(Key(station.uuid)).second;
        if (again || same) {
            ++result.duplicates;
            continue;
        }
        if (unreachable && moved[i]) ++result.replaced;
        else if (unreachable) result.lost.push_back(station);
        result.stations.push_back(std::move(station));
    }
    result.dead = result.lost.size();
    return result;
}

} // namespace maximus_studio::radio
