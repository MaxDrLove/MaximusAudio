// Channel list update: reads every source list, merges them, then probes each link on a pool of worker threads and
// keeps only the channels that answered with playable media (see IptvUpdate.h). Everything here is blocking and
// runs off the UI thread; the probe threads share only the Scheduler (mutex protected) and the atomic progress.
#include "IptvUpdate.h"

#include "Subtitles.h"
#include "UnicodeText.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace maximus_studio::iptv {
namespace {

// Probe limits. A list may be 16 MiB; a live stream is never read beyond kSampleBytes; HLS segments are only sampled
// (kSegmentBytes via a Range request); at most kProbeRequests requests are spent on one link, following at most
// kHops levels of nesting and kVariants variants per master playlist; kThreads probes run at once.
constexpr size_t kListBytes = 16u << 20;
constexpr size_t kSampleBytes = 64u << 10; // a live stream is cut there
constexpr size_t kSegmentBytes = 4096;
constexpr int kHops = 4;                   // list, variant, media playlist...
constexpr size_t kVariants = 4;
constexpr size_t kProbeRequests = 16;
constexpr size_t kThreads = 16;
constexpr int kPerHost = 6;                // links tested at once on the same server

// Ordinal (locale independent) case-insensitive prefix test; the length is taken from the prefix.
bool StartsNoCase(std::wstring_view text, std::wstring_view prefix) {
    return text.size() >= prefix.size() && CompareStringOrdinal(text.data(), static_cast<int>(prefix.size()), prefix.data(),
                                                                static_cast<int>(prefix.size()), TRUE) == CSTR_EQUAL;
}

bool EqualsNoCase(std::wstring_view a, std::wstring_view b) { return a.size() == b.size() && StartsNoCase(a, b); }

std::wstring_view Trimmed(std::wstring_view text) {
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring_view::npos) return {};
    return text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1);
}

// Splits on a single character and calls visit with each trimmed piece, including empty ones.
template <typename Visit>
void ForEachPart(std::wstring_view text, wchar_t separator, Visit&& visit) {
    for (size_t start = 0; start <= text.size();) {
        const size_t end = std::min(text.find(separator, start), text.size());
        visit(Trimmed(text.substr(start, end - start)));
        start = end + 1;
    }
}

// iptv-org: "News;Weather", "Undefined" for none.
std::wstring CleanGroup(std::wstring_view group) {
    std::wstring clean;
    ForEachPart(group, L';', [&](std::wstring_view part) {
        if (part.empty() || EqualsNoCase(part, L"Undefined")) return;
        if (!clean.empty()) clean += L", ";
        clean += part;
    });
    return clean;
}

// True when one of the semicolon-separated groups of an iptv-org entry equals the wanted category.
bool InCategory(std::wstring_view group, std::wstring_view category) {
    bool found = false;
    ForEachPart(group, L';', [&](std::wstring_view part) { found = found || EqualsNoCase(part, category); });
    return found;
}

// Reads attributes of an M3U tag line: a comma-separated list of KEY=value, where the value may be quoted and a quoted
// value may itself contain commas. The first colon ends the tag name; matching of the key is case-insensitive.
// METHOD=AES-128,URI="...": the value of an attribute, without its quotes.
std::wstring Attribute(std::wstring_view tag, std::wstring_view name) {
    constexpr size_t npos = std::wstring_view::npos;
    const size_t colon = tag.find(L':');
    if (colon == npos) return {};
    for (size_t pos = colon + 1; pos < tag.size();) {
        const size_t equal = tag.find(L'=', pos);
        if (equal == npos) break;
        const std::wstring_view key = Trimmed(tag.substr(pos, equal - pos));
        const size_t start = equal + 1;
        size_t end = npos;
        std::wstring_view value;
        if (start < tag.size() && tag[start] == L'"') {
            const size_t quote = tag.find(L'"', start + 1);
            value = tag.substr(start + 1, (quote == npos ? tag.size() : quote) - start - 1);
            if (quote != npos) end = tag.find(L',', quote);
        } else {
            end = tag.find(L',', start);
            value = Trimmed(tag.substr(start, (end == npos ? tag.size() : end) - start));
        }
        if (EqualsNoCase(key, name)) return std::wstring(value);
        if (end == npos) break;
        pos = end + 1;
    }
    return {};
}

// Wraps an HTTP status code as an HRESULT (FACILITY_HTTP) so a bad status travels with the other errors.
HRESULT HttpError(DWORD status) { return MAKE_HRESULT(SEVERITY_ERROR, FACILITY_HTTP, status); }

// Loads one source (http link or local file, at most 16 MiB) and parses it as a playlist. A bare HLS stream given as
// a list is turned into a single channel entry rather than a list of segments.
HRESULT ReadSource(const Source& source, media::Playlist& list) {
    std::string bytes;
    std::wstring base;
    if (media::IsWebLink(source.url)) {
        net::HttpResult http;
        const HRESULT hr = net::HttpSend({.url = source.url, .maxBytes = kListBytes, .mediaRead = net::HttpRequest::MediaRead::Playlist}, http);
        if (FAILED(hr)) return hr;
        if (http.status < 200 || http.status >= 300) return HttpError(http.status);
        base = media::IsWebLink(http.finalUrl) ? http.finalUrl : source.url;
        bytes = std::move(http.body);
    } else {
        base = media::LocalPath(source.url);
        if (base.empty()) return E_INVALIDARG;
        const HANDLE file = CreateFileW(base.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
        LARGE_INTEGER size{};
        HRESULT hr = S_OK;
        if (!GetFileSizeEx(file, &size)) hr = HRESULT_FROM_WIN32(GetLastError());
        else if (static_cast<unsigned long long>(size.QuadPart) > kListBytes) hr = HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        else {
            bytes.resize(static_cast<size_t>(size.QuadPart));
            DWORD read = 0;
            if (!::ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) hr = HRESULT_FROM_WIN32(GetLastError());
            bytes.resize(read);
        }
        CloseHandle(file);
        if (FAILED(hr)) return hr;
    }
    list = media::ParsePlaylist(subtitles::DecodeText(bytes), base, media::kChannelEntries);
    if (list.hls) list.entries.assign(1, media::Entry{.title = media::LinkTitle(source.url), .url = base}); // a single stream
    return S_OK;
}

// Normalised link used to avoid probing the same address twice: scheme and host in lower case, path kept as is (paths
// are case-sensitive), one trailing slash ignored.
std::wstring ProbeLinkKey(std::wstring_view link) {
    link = Trimmed(link);
    const size_t scheme = link.find(L"://");
    if (scheme == std::wstring_view::npos) return ToLower(link);
    std::wstring key = ToLower(link.substr(0, scheme + 3));
    const std::wstring_view rest = link.substr(scheme + 3);
    const size_t path = std::min(rest.find_first_of(L"/?#"), rest.size());
    key += ToLower(rest.substr(0, path));
    key.append(rest.substr(path));
    if (key.ends_with(L'/')) key.pop_back();
    return key;
}

// The first `bytes` of a link; a server that is busy (429, 503) gets a second chance.
bool Sample(const std::wstring& link, size_t bytes, bool ranged, net::HttpResult& http, const std::atomic<bool>& cancel) {
    net::HttpRequest request{.url = link, .maxBytes = bytes, .mediaRead = net::HttpRequest::MediaRead::Sample};
    if (ranged) {
        // Ranged requests may follow redirects: the Range header holds no credential, unlike a full request.
        request.headers = L"Range: bytes=0-" + std::to_wstring(bytes - 1) + L"\r\n";
        request.redirects = true; // the header carries no credential
    }
    for (int attempt = 0;; ++attempt) {
        if (FAILED(net::HttpSend(request, http))) return false;
        if (http.status >= 200 && http.status < 300) return true;
        if (attempt || (http.status != 429 && http.status != 503) || cancel) return false;
        Sleep(1500);
    }
}

// True when every byte is printable ASCII or tab, CR, LF: such a response is text, not media.
bool Printable(std::string_view bytes) {
    return std::all_of(bytes.begin(), bytes.end(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return (byte >= 0x20 && byte < 0x7F) || byte == '\t' || byte == '\r' || byte == '\n';
    });
}

// MPEG-TS: a sync byte every 188 bytes, from any of the first 188 (a live stream may start mid-packet).
bool TransportStream(std::string_view bytes) {
    for (size_t start = 0; start < 188 && start + 2 * 188 < bytes.size(); ++start) {
        // Several packets are checked (up to five 188-byte strides) so a lone 0x47 byte in random data is not enough.
        bool synced = true;
        for (size_t at = start; synced && at < bytes.size() && at < start + 5 * 188; at += 188) synced = bytes[at] == 0x47;
        if (synced) return true;
    }
    return false;
}

// Links grouped by server, tested in turns, at most kPerHost at once on each server.
class Scheduler {
public:
    // Round-robin over the hosts: the queue alternates between servers, so a long run of links on one server does not
    // leave the other threads waiting for it.
    explicit Scheduler(const std::vector<std::wstring>& links) {
        std::map<std::wstring, std::vector<size_t>> hosts;
        for (size_t i = 0; i < links.size(); ++i) hosts[media::LinkHost(links[i])].push_back(i);
        for (size_t round = 0; pending_.size() < links.size(); ++round)
            for (const auto& [host, items] : hosts)
                if (round < items.size()) pending_.push_back({items[round], host});
    }
    // Hands out the next link whose server has a free slot (fewer than kPerHost active). Waits in 250 ms steps while
    // every pending server is busy; false means cancelled or no work left. Every Take must be paired with Done.
    bool Take(size_t& index, std::wstring& host, const std::atomic<bool>& cancel) {
        std::unique_lock lock(mutex_);
        for (;;) {
            if (cancel || pending_.empty()) return false;
            const auto next = std::find_if(pending_.begin(), pending_.end(), [&](const Pending& item) { return active_[item.host] < kPerHost; });
            if (next != pending_.end()) {
                index = next->index;
                host = next->host;
                ++active_[host];
                pending_.erase(next);
                return true;
            }
            ready_.wait_for(lock, std::chrono::milliseconds(250));
        }
    }
    void Done(const std::wstring& host) {
        {
            std::lock_guard lock(mutex_);
            --active_[host];
        }
        ready_.notify_all();
    }

private:
    struct Pending {
        size_t index;
        std::wstring host;
    };
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<Pending> pending_;
    std::map<std::wstring, int> active_;
};

} // namespace

// Decides whether the first bytes of a response look like audio or video (see IptvUpdate.h). The ordering matters:
// text is rejected first, then MPEG-TS, ID3 (version 2.2 to 2.4), ISO-BMFF box names at offset 4 (fragmented or plain
// MP4), an ADTS or MPEG audio frame sync (11 set bits), and the Ogg, FLAC, Matroska (EBML header) and FLV signatures.
bool IsMediaSample(std::string_view bytes) {
    if (bytes.size() < 4 || Printable(bytes.substr(0, 16))) return false;
    const auto at = [&](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    if (TransportStream(bytes)) return true;
    if (bytes.starts_with("ID3") && at(3) >= 2 && at(3) <= 4) return true;
    if (bytes.size() >= 8) {
        static constexpr std::string_view boxes[] = {"ftyp", "styp", "moof", "sidx", "moov", "emsg", "prft", "mdat", "free"};
        const std::string_view type = bytes.substr(4, 4);
        if (std::find(std::begin(boxes), std::end(boxes), type) != std::end(boxes)) return true;
    }
    if (at(0) == 0xFF && (at(1) & 0xE0) == 0xE0) return true; // ADTS (AAC) or MPEG audio frame
    return bytes.starts_with("OggS") || bytes.starts_with("fLaC") || bytes.starts_with("\x1A\x45\xDF\xA3") ||
           bytes.starts_with("FLV\x01");
}

// Parses an M3U or HLS document line by line into Manifest flags and resolved links. Only the tags that decide how a
// link is tested are interpreted: TARGETDURATION marks a media playlist, KEY and SESSION-KEY decide between plain
// AES-128 (segments readable only as opaque bytes) and DRM that the player cannot open.
bool ReadManifest(std::wstring_view text, std::wstring_view base, Manifest& manifest) {
    manifest = {};
    const size_t start = text.find_first_not_of(L"\uFEFF \t\r\n");
    if (start == std::wstring_view::npos || !StartsNoCase(text.substr(start), L"#EXTM3U")) return false;
    ForEachPart(text.substr(start), L'\n', [&](std::wstring_view line) {
        if (line.empty()) return;
        if (line.front() != L'#') {
            if (std::wstring link = media::ResolveLink(base, line); !link.empty()) manifest.links.push_back(std::move(link));
            return;
        }
        if (StartsNoCase(line, L"#EXT-X-TARGETDURATION")) manifest.media = true;
        else if (StartsNoCase(line, L"#EXT-X-KEY:") || StartsNoCase(line, L"#EXT-X-SESSION-KEY:")) {
            const std::wstring method = Attribute(line, L"METHOD"), format = Attribute(line, L"KEYFORMAT");
            if (method.empty() || EqualsNoCase(method, L"NONE")) return;
            if (EqualsNoCase(method, L"AES-128") && (format.empty() || EqualsNoCase(format, L"identity"))) manifest.encrypted = true;
            else manifest.drm = true;
        }
    });
    return true;
}

// Duplicate detection key of a channel: its name without quality words (hd, sd, fhd, uhd, 4k), letter case, spaces and
// punctuation. Accents are kept, but composed and decomposed forms are normalised (NFC) to compare equal.
std::wstring ChannelKey(std::wstring_view title) {
    std::wstring key;
    for (const std::wstring& word : text::WordRuns(Describe(title).name)) {
        const std::wstring lower = text::Lower(text::Nfc(word)); // "Télé" with a combining accent is the same word; accents stay
        if (lower != L"hd" && lower != L"sd" && lower != L"fhd" && lower != L"uhd" && lower != L"4k") key += lower;
    }
    return key;
}

// Key that makes the same stream over http and https equal (scheme dropped, host lower-cased, path kept).
std::wstring LinkKey(std::wstring_view link) {
    link = Trimmed(link);
    for (const std::wstring_view scheme : {std::wstring_view(L"https://"), std::wstring_view(L"http://")}) {
        if (!StartsNoCase(link, scheme)) continue;
        const std::wstring_view rest = link.substr(scheme.size());
        const size_t path = std::min(rest.find_first_of(L"/?#"), rest.size());
        std::wstring key = ToLower(rest.substr(0, path));
        key.append(rest.substr(path));
        if (key.ends_with(L'/')) key.pop_back();
        return key;
    }
    return ToLower(link);
}

// Breadth-first probe of one link with a budget of kProbeRequests requests: a direct stream is recognised by its
// sample; a playlist is followed (a master list to its first kVariants variants, a media list to its first and last
// segment); other list formats (PLS, ASX, XSPF, bare links) contribute their entries as new candidates. The visited
// set prevents loops between lists that point at each other.
Verdict ProbeChannel(const std::wstring& link, const std::atomic<bool>& cancel) {
    switch (media::ClassifyLink(link)) {
    case media::LinkKind::File: {
        const std::wstring path = media::LocalPath(link);
        const DWORD attributes = path.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY) ? Verdict::File : Verdict::Dead;
    }
    case media::LinkKind::WebPage: {
        net::HttpResult http;
        const bool found = SUCCEEDED(net::HttpSend({.url = link, .maxBytes = 1, .mediaRead = net::HttpRequest::MediaRead::Probe}, http)) &&
                           http.status >= 200 && http.status < 300;
        return found ? Verdict::WebPage : Verdict::Dead;
    }
    case media::LinkKind::Stream:
    case media::LinkKind::Playlist: break;
    default: return Verdict::Dead;
    }
    if (!media::IsWebLink(link)) return Verdict::Dead; // rtsp, mms
    std::deque<std::pair<std::wstring, int>> pending{{link, 0}};
    std::unordered_set<std::wstring> visited{ProbeLinkKey(link)};
    size_t probes = 0;
    while (!pending.empty() && probes < kProbeRequests && !cancel) {
        std::wstring next = std::move(pending.front().first);
        const int depth = pending.front().second;
        pending.pop_front();
        if (depth >= kHops) continue;
        net::HttpResult http;
        ++probes;
        if (!Sample(next, kSampleBytes, false, http, cancel)) continue;
        if (IsMediaSample(http.body)) return Verdict::Stream;
        const std::wstring base = media::IsWebLink(http.finalUrl) ? http.finalUrl : next;
        const std::wstring text = subtitles::DecodeText(http.body);
        Manifest manifest;
        if (!ReadManifest(text, base, manifest)) {
            if (text.find(L"<MPD") != std::wstring::npos) return Verdict::Dash;
            // PLS, ASX, XSPF, a list of bare links...: radios are often announced by such a list.
            for (const media::Entry& entry : media::ParsePlaylist(text, base, kVariants).entries) {
                if (media::IsWebLink(entry.url) && probes + pending.size() < kProbeRequests && visited.insert(ProbeLinkKey(entry.url)).second)
                    pending.emplace_back(entry.url, depth + 1);
            }
            continue;
        }
        if (manifest.drm || manifest.links.empty()) continue;
        if (!manifest.media) {
            for (size_t i = 0; i < std::min(kVariants, manifest.links.size()) && probes + pending.size() < kProbeRequests; ++i) {
                if (visited.insert(ProbeLinkKey(manifest.links[i])).second)
                    pending.emplace_back(manifest.links[i], depth + 1);
            }
            continue;
        }
        for (const std::wstring* segment : {&manifest.links.front(), &manifest.links.back()}) {
            if (cancel || probes >= kProbeRequests) break;
            net::HttpResult part{};
            ++probes;
            if (Sample(*segment, kSegmentBytes, true, part, cancel) && (manifest.encrypted ? !part.body.empty() : IsMediaSample(part.body)))
                return manifest.encrypted ? Verdict::EncryptedHls : Verdict::Hls;
            if (manifest.links.size() == 1) break;
        }
    }
    return Verdict::Dead;
}

// Probes all links on up to kThreads threads, the calling thread included. Each worker pulls the next link from the
// Scheduler, which spreads the load over servers. Each worker writes a different slot of `verdicts`, so no lock is needed.
std::vector<Verdict> ProbeLinks(const std::vector<std::wstring>& links, UpdateProgress& progress, const std::function<void()>& changed) {
    std::vector<Verdict> verdicts(links.size(), Verdict::Dead); // a link that was not reached (cancelled) stays dead
    Scheduler scheduler(links);
    const auto work = [&] {
        size_t index = 0;
        std::wstring host;
        while (scheduler.Take(index, host, progress.cancel)) {
            verdicts[index] = ProbeChannel(links[index], progress.cancel);
            scheduler.Done(host);
            ++progress.done;
            if (changed) changed();
        }
    };
    std::vector<std::thread> threads;
    for (size_t i = 1; i < std::min(kThreads, links.size()); ++i) {
        try {
            threads.emplace_back(work);
        } catch (...) {
            break; // fewer threads: slower, not wrong
        }
    }
    work();
    for (std::thread& thread : threads) thread.join();
    return verdicts;
}

// Three phases: 1) read and merge the sources in order of preference, dropping duplicate links and applying the
// category filter and group cleanup; 2) probe every merged link; 3) drop dead links and collapse channels that
// share a name (optionally per group), keeping the first, which is the preferred source.
UpdateResult Update(const std::vector<Source>& sources, bool groupNames, UpdateProgress& progress, const std::function<void()>& changed) {
    UpdateResult result;
    std::vector<media::Entry> merged;
    std::unordered_set<std::wstring> links;
    for (const Source& source : sources) {
        if (progress.cancel) {
            result.cancelled = true;
            return result;
        }
        media::Playlist list;
        if (const HRESULT hr = ReadSource(source, list); FAILED(hr)) {
            // A missing optional list (404) is expected; any other failure is remembered but the update goes on.
            if (!(source.optional && hr == HttpError(404)) && SUCCEEDED(result.error)) result.error = hr;
            continue;
        }
        ++result.sources;
        for (media::Entry& entry : list.entries) {
            if (!source.category.empty() && !InCategory(entry.group, source.category)) continue;
            entry.group = source.dropGroup ? std::wstring() : CleanGroup(entry.group);
            if (!links.insert(ProbeLinkKey(entry.url)).second) {
                ++result.duplicates;
                continue;
            }
            merged.push_back(std::move(entry));
        }
    }
    if (!result.sources) return result;
    result.tested = merged.size();
    progress.total = merged.size();
    if (changed) changed();

    std::vector<std::wstring> urls;
    urls.reserve(merged.size());
    for (const media::Entry& entry : merged) urls.push_back(entry.url);
    const std::vector<Verdict> verdicts = ProbeLinks(urls, progress, changed);
    if (progress.cancel) {
        result.cancelled = true;
        return result;
    }

    std::unordered_set<std::wstring> names;
    for (size_t i = 0; i < merged.size(); ++i) {
        if (verdicts[i] == Verdict::Dead) {
            ++result.dead;
            continue;
        }
        std::wstring key = ChannelKey(merged[i].title);
        // The control character prefix keeps nameless channels apart from named ones in the same set.
        if (key.empty()) key = L"\x1" + LinkKey(merged[i].url); // nameless: only the same link is the same channel
        if (groupNames) key += L'\n' + text::Lower(text::Nfc(merged[i].group));
        if (!names.insert(std::move(key)).second) {
            ++result.duplicates;
            continue;
        }
        result.channels.push_back(std::move(merged[i]));
    }
    return result;
}

} // namespace maximus_studio::iptv
