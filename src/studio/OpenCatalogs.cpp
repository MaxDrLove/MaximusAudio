// Open catalogs of the Player (Apple Podcasts directory, Audius, Internet Archive): builds the search and metadata
// request URLs, parses their JSON answers into SearchResult and playlist entries, and runs a search end to end.
// The Parse* and *Url functions are pure; CatalogSearch and ResolveArchive block on the network (net::HttpSend), so the
// Player calls them from a worker thread. Answers come from third-party services and are treated as untrusted: every
// id, URL and number is validated before it is used.
#include "OpenCatalogs.h"

#include "StudioCore.h"
#include "UnicodeText.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <iterator>
#include <unordered_map>

namespace maximus_studio::online {
namespace {

// Between the parts of a result detail line: a middle dot with two spaces on each side.
constexpr wchar_t kSeparator[] = L"  \u00B7  ";

// Detail line of a result (duration, date, genre...): the non-empty parts joined by kSeparator.
std::wstring Joined(std::initializer_list<std::wstring_view> parts) {
    std::wstring text;
    for (const auto part : parts) {
        if (part.empty()) continue;
        if (!text.empty()) text += kSeparator;
        text += part;
    }
    return text;
}

// ASCII-only lower-casing and character class: enough for format names, Lucene words and identifiers.
std::wstring Lower(std::wstring_view text) {
    std::wstring out(text);
    for (auto& c : out) if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
    return out;
}

bool IsAlnum(wchar_t c) { return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9'); }

// Text of a field that is a string or an array of strings (the Archive gives both): the first `most` joined.
std::wstring Texts(const net::JsonValue& item, std::wstring_view key, size_t most = 2) {
    const net::JsonValue* value = item.Find(key);
    if (!value) return {};
    if (value->kind == net::JsonValue::Kind::String) return value->text;
    if (value->kind == net::JsonValue::Kind::Number && std::isfinite(value->number))
        return std::to_wstring(static_cast<long long>(value->number));
    std::wstring text;
    if (value->kind != net::JsonValue::Kind::Array) return text;
    size_t used = 0;
    for (const auto& part : value->items) {
        if (part.kind != net::JsonValue::Kind::String || part.text.empty() || used == most) continue;
        if (!text.empty()) text += L", ";
        text += part.text;
        ++used;
    }
    return text;
}

// One line of text, NFC, invisible characters removed, UTF-8 read as Windows-1252 repaired (some Archive files carry
// such tags): titles reach list boxes and the status line.
std::wstring Clean(std::wstring_view text) { return text::CleanQuery(text::RepairMojibake(text)); }

// Unknown durations (0) show nothing rather than "0:00".
std::wstring Duration(double seconds) { return seconds > 0.0 ? media::FormatTime(seconds) : std::wstring(); }

// Downloads one JSON document (at most 8 MB) with the tolerant parser. A non-2xx status or a service-reported error
// becomes ERROR_INVALID_DATA, with the service's own message in `error` when it sent one (HTTP and the status number
// otherwise); a transport failure is returned as it is.
HRESULT FetchJson(const std::wstring& url, net::JsonValue& json, std::wstring& error) {
    net::HttpRequest request;
    request.url = url;
    request.maxBytes = 8u << 20;
    net::HttpResult response;
    const HRESULT hr = net::HttpSend(request, response);
    if (FAILED(hr)) return hr;
    const bool parsed = net::ParseJson(response.body, json, true);
    if (response.status / 100 != 2) {
        error = parsed ? ServiceError(json) : std::wstring();
        if (error.empty()) error = L"HTTP " + std::to_wstring(response.status);
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    if (!parsed) {
        error = Tr(L"Invalid JSON response");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    if (!(error = ServiceError(json)).empty()) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    return S_OK;
}

// Lucene query of the Archive: the words of the user, special characters escaped, operators made plain words.
std::wstring ArchiveWords(std::wstring_view query) {
    std::wstring words;
    for (const std::wstring& word : text::Words(query)) {
        std::wstring escaped;
        for (const wchar_t c : word) {
            if (wcschr(L"+-&|!(){}[]^\"~*?:\\/", c)) escaped += L'\\';
            escaped += c;
        }
        // The uppercase words AND, OR, NOT and TO would be read as Lucene operators; in lower case they are plain words.
        if (escaped == L"AND" || escaped == L"OR" || escaped == L"NOT" || escaped == L"TO") escaped = Lower(escaped);
        if (!words.empty()) words += L' ';
        words += escaped;
    }
    return words;
}

// Percent-encodes each segment of a file path inside an Archive item but keeps the slashes between segments.
std::wstring EncodePath(std::wstring_view path) {
    std::wstring out;
    size_t start = 0;
    while (start <= path.size()) {
        const size_t slash = path.find(L'/', start);
        if (!out.empty() || start) out += L'/';
        out += net::UrlEncode(path.substr(start, slash == std::wstring_view::npos ? std::wstring_view::npos : slash - start));
        if (slash == std::wstring_view::npos) break;
        start = slash + 1;
    }
    return out;
}

// Case-insensitive substring test, used on the free-form format names of the Archive.
bool Has(std::wstring_view format, std::wstring_view part) { return Lower(format).find(Lower(part)) != std::wstring::npos; }

// Lower is better; -1: not a format of this kind the Media Engine plays.
int AudioRank(std::wstring_view format) {
    if (format == L"VBR MP3") return 0;
    if (Has(format, L"MP3")) return 1;
    if (Has(format, L"AAC") || format == L"M4A") return 2;
    if (Has(format, L"FLAC")) return 3;
    if (format == L"Apple Lossless Audio") return 4;
    if (format == L"WAVE") return 5;
    if (format == L"Ogg Vorbis") return 6;
    return -1;
}

// Same idea for video: the position in the list is the rank, so h.264 wins over the others.
int VideoRank(std::wstring_view format) {
    static constexpr std::wstring_view kOrder[] = {L"h.264", L"MPEG4", L"h.264 IA", L"512Kb MPEG4", L"HiRes MPEG4", L"Matroska"};
    const auto found = std::find(std::begin(kOrder), std::end(kOrder), format);
    return found == std::end(kOrder) ? -1 : static_cast<int>(found - std::begin(kOrder));
}

// Title fallback for an untitled file: the name without its folders and extension.
std::wstring Stem(std::wstring_view name) {
    const size_t slash = name.find_last_of(L'/');
    if (slash != std::wstring_view::npos) name.remove_prefix(slash + 1);
    const size_t dot = name.find_last_of(L'.');
    return std::wstring(dot == std::wstring_view::npos || dot == 0 ? name : name.substr(0, dot));
}

// Archive track and disc tags are free text such as 3 or 3/12: the leading digits count, and 0 means none or implausible.
int TrackNumber(std::wstring_view track) {
    int number = 0;
    for (const wchar_t c : track) {
        if (c < L'0' || c > L'9') break;
        number = number * 10 + (c - L'0');
        if (number > 100000) return 0;
    }
    return number;
}

// The same number read from a JSON field, which may be a number or a string; 0 when the field is missing or invalid.
int TrackNumber(const net::JsonValue& item, std::wstring_view key) {
    const net::JsonValue* value = item.Find(key);
    if (!value) return 0;
    if (value->kind == net::JsonValue::Kind::Number && std::isfinite(value->number) && value->number > 0.0 && value->number <= 100000.0)
        return static_cast<int>(value->number);
    return TrackNumber(value->kind == net::JsonValue::Kind::String ? std::wstring_view(value->text) : std::wstring_view());
}

} // namespace

bool IsCatalog(Service service) { return service == Service::Podcasts || service == Service::Audius || service == Service::Archive; }

// iTunes Search API, episodes only; count is clamped to 1..200 and the query is percent-encoded.
std::wstring PodcastSearchUrl(std::wstring_view query, int count) {
    return L"https://itunes.apple.com/search?media=podcast&entity=podcastEpisode&limit=" + std::to_wstring(std::clamp(count, 1, 200)) +
           L"&term=" + net::UrlEncode(query);
}

// Episodes of the results array. An item needs a web link as episodeUrl (the publisher's own file) and a title;
// duplicate links are dropped. trackTimeMillis is in milliseconds and becomes seconds; implausible values give 0.
std::vector<SearchResult> ParsePodcastEpisodes(const net::JsonValue& json) {
    std::vector<SearchResult> results;
    const net::JsonValue* items = json.Find(L"results");
    if (!items || items->kind != net::JsonValue::Kind::Array) return results;
    for (const auto& item : items->items) {
        const std::wstring kind = item.String(L"wrapperType");
        if (!kind.empty() && kind != L"podcastEpisode") continue;
        SearchResult result;
        result.url = item.String(L"episodeUrl");
        if (!media::IsWebLink(result.url) || std::any_of(results.begin(), results.end(), [&](const SearchResult& r) { return r.url == result.url; }))
            continue;
        result.title = Clean(item.String(L"trackName"));
        if (result.title.empty()) continue;
        result.author = Clean(item.String(L"collectionName"));
        result.page = item.String(L"trackViewUrl");
        if (!media::IsWebLink(result.page)) result.page.clear();
        result.id = item.Find(L"trackId") ? std::to_wstring(static_cast<long long>(item.Number(L"trackId"))) : std::wstring();
        const double millis = item.Number(L"trackTimeMillis");
        result.duration = std::isfinite(millis) && millis > 0.0 && millis < 1e10 ? millis / 1000.0 : 0.0;
        const std::wstring date = item.String(L"releaseDate").substr(0, 10);
        result.detail = Joined({Duration(result.duration), date});
        results.push_back(std::move(result));
    }
    return results;
}

std::wstring AudiusSearchUrl(std::wstring_view query, int count) {
    return std::wstring(kAudiusApi) + L"tracks/search?query=" + net::UrlEncode(query) + L"&limit=" + std::to_wstring(std::clamp(count, 1, 100)) +
           L"&app_name=" + kAudiusApp;
}

std::wstring AudiusTrendingUrl(int count) {
    return std::wstring(kAudiusApi) + L"tracks/trending?limit=" + std::to_wstring(std::clamp(count, 1, 100)) + L"&app_name=" + kAudiusApp;
}

// Audius track ids are short alphanumeric strings; anything else is refused instead of being put in a URL.
std::wstring AudiusStreamUrl(std::wstring_view id) {
    if (id.empty() || id.size() > 32 || !std::all_of(id.begin(), id.end(), IsAlnum)) return {};
    return std::wstring(kAudiusApi) + L"tracks/" + std::wstring(id) + L"/stream?app_name=" + kAudiusApp;
}

// Tracks of the data array. Tracks that are not streamable, are deleted or are gated are skipped; the stream URL is
// built from the id, and the duration is in seconds. The permalink is only used when it is a plain path on audius.co.
std::vector<SearchResult> ParseAudiusTracks(const net::JsonValue& json) {
    std::vector<SearchResult> results;
    const net::JsonValue* items = json.Find(L"data");
    if (!items || items->kind != net::JsonValue::Kind::Array) return results;
    for (const auto& item : items->items) {
        if (!item.Bool(L"is_streamable", true) || item.Bool(L"is_delete", false)) continue;
        if (const net::JsonValue* access = item.Find(L"access"); access && access->kind == net::JsonValue::Kind::Object && !access->Bool(L"stream", true))
            continue; // gated: the stream needs a purchase or a follow
        SearchResult result;
        result.id = item.String(L"id");
        result.url = AudiusStreamUrl(result.id);
        if (result.url.empty() || std::any_of(results.begin(), results.end(), [&](const SearchResult& r) { return r.id == result.id; })) continue;
        result.title = Clean(item.String(L"title"));
        if (result.title.empty()) continue;
        if (const net::JsonValue* user = item.Find(L"user")) {
            result.author = Clean(user->String(L"name"));
            if (result.author.empty()) result.author = Clean(user->String(L"handle"));
        }
        const std::wstring permalink = item.String(L"permalink");
        if (permalink.starts_with(L"/") && permalink.find_first_of(L" \"<>\\") == std::wstring::npos) result.page = L"https://audius.co" + permalink;
        const double seconds = item.Number(L"duration");
        result.duration = std::isfinite(seconds) && seconds > 0.0 && seconds < 1e7 ? seconds : 0.0;
        result.detail = Joined({Duration(result.duration), Clean(item.String(L"genre"))});
        results.push_back(std::move(result));
    }
    return results;
}

std::wstring ArchiveSearchUrl(std::wstring_view query, int count) {
    const std::wstring words = ArchiveWords(query);
    const std::wstring q = L"(title:(" + words + L") OR creator:(" + words + L") OR subject:(" + words +
                           L")) AND mediatype:(audio OR movies) AND NOT access-restricted-item:true AND NOT collection:(deemphasize OR tvarchive)";
    // The fl[] parameters (written percent-encoded) list the fields wanted; the items come most downloaded first.
    return L"https://archive.org/advancedsearch.php?q=" + net::UrlEncode(q) +
           L"&fl%5B%5D=identifier&fl%5B%5D=title&fl%5B%5D=creator&fl%5B%5D=mediatype&fl%5B%5D=year&sort%5B%5D=downloads%20desc&rows=" +
           std::to_wstring(std::clamp(count, 1, 100)) + L"&output=json";
}

// Documents of response.docs. The item page serves both as the link to play (resolved later into files) and as the
// page to open; only valid identifiers are kept.
std::vector<SearchResult> ParseArchiveSearch(const net::JsonValue& json) {
    std::vector<SearchResult> results;
    const net::JsonValue* response = json.Find(L"response");
    const net::JsonValue* docs = response ? response->Find(L"docs") : nullptr;
    if (!docs || docs->kind != net::JsonValue::Kind::Array) return results;
    for (const auto& doc : docs->items) {
        SearchResult result;
        result.id = doc.String(L"identifier");
        if (!IsArchiveIdentifier(result.id) || std::any_of(results.begin(), results.end(), [&](const SearchResult& r) { return r.id == result.id; }))
            continue;
        result.url = result.page = ArchiveItemUrl(result.id);
        result.title = Clean(Texts(doc, L"title", 1));
        if (result.title.empty()) result.title = result.id;
        result.author = Clean(Texts(doc, L"creator"));
        result.detail = Joined({doc.String(L"mediatype") == L"movies" ? Tr(L"Video") : L"", Texts(doc, L"year", 1)});
        results.push_back(std::move(result));
    }
    return results;
}

// An identifier is 1 to 100 letters, digits, underscores, hyphens or dots and does not start with a dot, which keeps it
// safe to put in a URL path.
bool IsArchiveIdentifier(std::wstring_view id) {
    return !id.empty() && id.size() <= 100 && id.front() != L'.' &&
           std::all_of(id.begin(), id.end(), [](wchar_t c) { return IsAlnum(c) || c == L'_' || c == L'-' || c == L'.'; });
}

std::wstring ArchiveItemUrl(std::wstring_view id) { return IsArchiveIdentifier(id) ? L"https://archive.org/details/" + std::wstring(id) : std::wstring(); }

// Only the details pages of archive.org and www.archive.org count; the id ends at the next slash, query or fragment.
std::wstring ArchiveIdentifier(std::wstring_view url) {
    if (!media::IsWebLink(url)) return {};
    const std::wstring host = media::LinkHost(url);
    if (host != L"archive.org" && host != L"www.archive.org") return {};
    const size_t scheme = url.find(L"://");
    const size_t path = url.find(L'/', scheme + 3);
    if (path == std::wstring_view::npos) return {};
    std::wstring_view rest = url.substr(path);
    if (!rest.starts_with(L"/details/")) return {};
    rest.remove_prefix(9);
    const std::wstring id(rest.substr(0, rest.find_first_of(L"/?#")));
    return IsArchiveIdentifier(id) ? id : std::wstring();
}

std::wstring ArchiveMetadataUrl(std::wstring_view id) {
    return IsArchiveIdentifier(id) ? L"https://archive.org/metadata/" + std::wstring(id) : std::wstring();
}

std::vector<media::Entry> ParseArchiveFiles(const net::JsonValue& json, std::wstring_view id, size_t limit) {
    std::vector<media::Entry> entries;
    const net::JsonValue* files = json.Find(L"files");
    if (!IsArchiveIdentifier(id) || !files || files->kind != net::JsonValue::Kind::Array || json.Bool(L"is_dark", false)) return entries;
    // A candidate file: its JSON item, kept for the tags, with the name and the format used to rank it.
    struct File {
        const net::JsonValue* item;
        std::wstring name, format;
    };
    // Files are sorted into audio and video by their format name; names with a double dot and private files are dropped.
    std::vector<File> audioFiles, videoFiles;
    for (const auto& item : files->items) {
        File file{&item, item.String(L"name"), item.String(L"format")};
        if (file.name.empty() || file.name.find(L"..") != std::wstring::npos || item.String(L"private") == L"true") continue;
        if (AudioRank(file.format) >= 0) audioFiles.push_back(std::move(file));
        else if (VideoRank(file.format) >= 0) videoFiles.push_back(std::move(file));
    }
    std::vector<File> usable;
    // One file per track: tracks are keyed by disc and track number, or by the folded title when the file has no
    // number. Of several encodings of the same track, the best-ranked one is kept.
    if (!audioFiles.empty()) {
        std::unordered_map<std::wstring, size_t> byTrack;
        for (File& file : audioFiles) {
            const int track = TrackNumber(*file.item, L"track"), disc = TrackNumber(*file.item, L"disc");
            std::wstring title = Clean(file.item->String(L"title"));
            if (title.empty()) title = Stem(file.name);
            std::wstring key = track > 0 ? L"audio:" + std::to_wstring(disc) + L":" + std::to_wstring(track)
                                         : L"audio:" + text::FoldKey(title);
            if (key.ends_with(L':')) key += file.name;
            const auto [at, inserted] = byTrack.emplace(std::move(key), usable.size());
            if (inserted) {
                usable.push_back(std::move(file));
            } else if (AudioRank(file.format) < AudioRank(usable[at->second].format)) {
                usable[at->second] = std::move(file);
            }
        }
    } else {
        // No audio: keep the videos of the single best format only.
        if (videoFiles.empty()) return entries;
        const auto best = std::min_element(videoFiles.begin(), videoFiles.end(),
                                           [](const File& a, const File& b) { return VideoRank(a.format) < VideoRank(b.format); });
        const std::wstring format = best->format;
        std::copy_if(videoFiles.begin(), videoFiles.end(), std::back_inserter(usable),
                     [&](const File& file) { return file.format == format; });
    }
    // When every file has a track number the playlist follows it (then the disc); otherwise, and for ties, file names
    // are compared in natural order.
    const bool numbered = std::all_of(usable.begin(), usable.end(), [](const File& f) { return TrackNumber(*f.item, L"track") > 0; });
    std::stable_sort(usable.begin(), usable.end(), [&](const File& a, const File& b) {
        if (numbered) {
            const int x = TrackNumber(*a.item, L"track"), y = TrackNumber(*b.item, L"track");
            if (x != y) return x < y;
            const int dx = TrackNumber(*a.item, L"disc"), dy = TrackNumber(*b.item, L"disc");
            if (dx != dy) return dx < dy;
        }
        return text::CompareNames(a.name, b.name) < 0;
    });
    for (const File& file : usable) {
        if (entries.size() >= limit) break;
        media::Entry entry;
        entry.title = Clean(file.item->String(L"title"));
        if (entry.title.empty()) entry.title = Clean(Stem(file.name));
        // Download address of a file: the item identifier, then the percent-encoded path of the file inside the item.
        entry.url = L"https://archive.org/download/" + std::wstring(id) + L"/" + EncodePath(file.name);
        entries.push_back(std::move(entry));
    }
    return entries;
}

HRESULT CatalogSearch(Service service, std::wstring_view query, std::vector<SearchResult>& results, std::wstring& error) {
    results.clear();
    error.clear();
    if (!IsCatalog(service)) return E_INVALIDARG;
    if (query.empty() && service != Service::Audius) return S_OK; // nothing to list without a query
    const std::wstring url = service == Service::Podcasts ? PodcastSearchUrl(query)
                             : service == Service::Audius ? (query.empty() ? AudiusTrendingUrl() : AudiusSearchUrl(query))
                                                          : ArchiveSearchUrl(query);
    net::JsonValue json;
    if (const HRESULT hr = FetchJson(url, json, error); FAILED(hr)) return hr;
    // Each service wraps its list differently (results, data, or docs inside response); check it is an array first.
    const wchar_t* expected = service == Service::Podcasts ? L"results" : service == Service::Audius ? L"data" : L"response";
    const net::JsonValue* payload = json.Find(expected);
    if (service == Service::Archive && payload && payload->kind == net::JsonValue::Kind::Object) payload = payload->Find(L"docs");
    if (!payload || payload->kind != net::JsonValue::Kind::Array) {
        error = Tr(L"Invalid service response");
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    results = service == Service::Podcasts ? ParsePodcastEpisodes(json) : service == Service::Audius ? ParseAudiusTracks(json)
                                                                                                     : ParseArchiveSearch(json);
    if (service == Service::Archive) {
        // Sorted by downloads, the Archive puts popular items whose subjects merely mention the words first: the items
        // whose title or creator has every word come first, each group keeping that order.
        const std::vector<std::wstring> words = text::Words(query);
        std::stable_partition(results.begin(), results.end(), [&](const SearchResult& result) {
            return std::all_of(words.begin(), words.end(),
                               [&](const std::wstring& word) { return text::Contains(result.title, word) || text::Contains(result.author, word); });
        });
    }
    return S_OK;
}

// Reads the metadata of an Archive item and turns its playable files into a playlist.
HRESULT ResolveArchive(std::wstring_view id, media::Playlist& playlist, std::wstring& error) {
    playlist = {};
    error.clear();
    const std::wstring url = ArchiveMetadataUrl(id);
    if (url.empty()) return E_INVALIDARG;
    net::JsonValue json;
    if (const HRESULT hr = FetchJson(url, json, error); FAILED(hr)) return hr;
    playlist.entries = ParseArchiveFiles(json, id);
    return playlist.entries.empty() ? HRESULT_FROM_WIN32(ERROR_NOT_FOUND) : S_OK;
}

} // namespace maximus_studio::online
