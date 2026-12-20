// Built-in channel lists of the TV feature (see IptvLists.h): the country and topic tables, the download addresses of
// the Free-TV and iptv-org projects, the local cache of the last lists read, and parsing of the markers that those
// projects append to channel titles. The cache functions are thread-safe (the directory is guarded by a mutex) because
// lists are fetched and updated on worker threads while the UI reads the copies.
#include "IptvLists.h"

#include <shlobj.h>

#include <algorithm>
#include <mutex>

namespace maximus_studio::iptv {
namespace {

// Topic lists published by Free-TV (the zz_ prefix is the project naming). The last two columns link a topic to the
// iptv-org list of the same subject: ISO 639-3 language code and category; nullptr means iptv-org has no counterpart.
// The display names are marked for translation and resolved when shown.
constexpr Topic kTopics[] = {
    {L"zz_news_en", TrNoop(L"News (English)"), L"eng", L"News"},
    {L"zz_news_es", TrNoop(L"News (Spanish)"), L"spa", L"News"},
    {L"zz_news_ar", TrNoop(L"News (Arabic)"), L"ara", L"News"},
    {L"zz_documentaries_en", TrNoop(L"Documentaries (English)"), L"eng", L"Documentary"},
    {L"zz_music_en", TrNoop(L"Music (English)"), L"eng", L"Music"},
    {L"zz_movies", TrNoop(L"Movies (English)"), L"eng", L"Movies"},
    {L"zz_vod_it", TrNoop(L"Italy (VOD)"), nullptr, nullptr},
};

// Countries with a Free-TV list: playlist slug (file name part), ISO 3166-1 alpha-2 code and English display name
// (marked for translation). Grouped roughly by region; XK is the user-assigned code commonly used for Kosovo.
constexpr Country kCountries[] = {
    {L"usa", L"US", TrNoop(L"United States")},
    {L"canada", L"CA", TrNoop(L"Canada")},
    {L"uk", L"GB", TrNoop(L"United Kingdom")},
    {L"ireland", L"IE", TrNoop(L"Ireland")},
    {L"australia", L"AU", TrNoop(L"Australia")},
    {L"india", L"IN", TrNoop(L"India")},
    {L"japan", L"JP", TrNoop(L"Japan")},
    {L"china", L"CN", TrNoop(L"China")},
    {L"hong_kong", L"HK", TrNoop(L"Hong Kong")},
    {L"macau", L"MO", TrNoop(L"Macao")},
    {L"taiwan", L"TW", TrNoop(L"Taiwan")},
    {L"north_korea", L"KP", TrNoop(L"North Korea")},
    {L"korea", L"KR", TrNoop(L"South Korea")},
    {L"mongolia", L"MN", TrNoop(L"Mongolia")},
    {L"kazakhstan", L"KZ", TrNoop(L"Kazakhstan")},
    {L"turkmenistan", L"TM", TrNoop(L"Turkmenistan")},
    {L"indonesia", L"ID", TrNoop(L"Indonesia")},
    {L"denmark", L"DK", TrNoop(L"Denmark")},
    {L"faroe_islands", L"FO", TrNoop(L"Faroe Islands")},
    {L"greenland", L"GL", TrNoop(L"Greenland")},
    {L"finland", L"FI", TrNoop(L"Finland")},
    {L"iceland", L"IS", TrNoop(L"Iceland")},
    {L"norway", L"NO", TrNoop(L"Norway")},
    {L"sweden", L"SE", TrNoop(L"Sweden")},
    {L"estonia", L"EE", TrNoop(L"Estonia")},
    {L"latvia", L"LV", TrNoop(L"Latvia")},
    {L"lithuania", L"LT", TrNoop(L"Lithuania")},
    {L"belgium", L"BE", TrNoop(L"Belgium")},
    {L"netherlands", L"NL", TrNoop(L"Netherlands")},
    {L"luxembourg", L"LU", TrNoop(L"Luxembourg")},
    {L"germany", L"DE", TrNoop(L"Germany")},
    {L"austria", L"AT", TrNoop(L"Austria")},
    {L"switzerland", L"CH", TrNoop(L"Switzerland")},
    {L"poland", L"PL", TrNoop(L"Poland")},
    {L"czech_republic", L"CZ", TrNoop(L"Czechia")},
    {L"slovakia", L"SK", TrNoop(L"Slovakia")},
    {L"hungary", L"HU", TrNoop(L"Hungary")},
    {L"romania", L"RO", TrNoop(L"Romania")},
    {L"moldova", L"MD", TrNoop(L"Moldova")},
    {L"bulgaria", L"BG", TrNoop(L"Bulgaria")},
    {L"france", L"FR", TrNoop(L"France")},
    {L"italy", L"IT", TrNoop(L"Italy")},
    {L"portugal", L"PT", TrNoop(L"Portugal")},
    {L"spain", L"ES", TrNoop(L"Spain")},
    {L"russia", L"RU", TrNoop(L"Russia")},
    {L"belarus", L"BY", TrNoop(L"Belarus")},
    {L"ukraine", L"UA", TrNoop(L"Ukraine")},
    {L"armenia", L"AM", TrNoop(L"Armenia")},
    {L"azerbaijan", L"AZ", TrNoop(L"Azerbaijan")},
    {L"georgia", L"GE", TrNoop(L"Georgia")},
    {L"bosnia_and_herzegovina", L"BA", TrNoop(L"Bosnia and Herzegovina")},
    {L"croatia", L"HR", TrNoop(L"Croatia")},
    {L"montenegro", L"ME", TrNoop(L"Montenegro")},
    {L"north_macedonia", L"MK", TrNoop(L"North Macedonia")},
    {L"serbia", L"RS", TrNoop(L"Serbia")},
    {L"slovenia", L"SI", TrNoop(L"Slovenia")},
    {L"albania", L"AL", TrNoop(L"Albania")},
    {L"kosovo", L"XK", TrNoop(L"Kosovo")},
    {L"greece", L"GR", TrNoop(L"Greece")},
    {L"cyprus", L"CY", TrNoop(L"Cyprus")},
    {L"andorra", L"AD", TrNoop(L"Andorra")},
    {L"malta", L"MT", TrNoop(L"Malta")},
    {L"monaco", L"MC", TrNoop(L"Monaco")},
    {L"san_marino", L"SM", TrNoop(L"San Marino")},
    {L"egypt", L"EG", TrNoop(L"Egypt")},
    {L"iran", L"IR", TrNoop(L"Iran")},
    {L"iraq", L"IQ", TrNoop(L"Iraq")},
    {L"israel", L"IL", TrNoop(L"Israel")},
    {L"lebanon", L"LB", TrNoop(L"Lebanon")},
    {L"qatar", L"QA", TrNoop(L"Qatar")},
    {L"saudi_arabia", L"SA", TrNoop(L"Saudi Arabia")},
    {L"turkey", L"TR", TrNoop(L"Turkey")},
    {L"united_arab_emirates", L"AE", TrNoop(L"United Arab Emirates")},
    {L"argentina", L"AR", TrNoop(L"Argentina")},
    {L"chile", L"CL", TrNoop(L"Chile")},
    {L"costa_rica", L"CR", TrNoop(L"Costa Rica")},
    {L"dominican_republic", L"DO", TrNoop(L"Dominican Republic")},
    {L"mexico", L"MX", TrNoop(L"Mexico")},
    {L"paraguay", L"PY", TrNoop(L"Paraguay")},
    {L"peru", L"PE", TrNoop(L"Peru")},
    {L"venezuela", L"VE", TrNoop(L"Venezuela")},
    {L"brazil", L"BR", TrNoop(L"Brazil")},
    {L"trinidad", L"TT", TrNoop(L"Trinidad and Tobago")},
    {L"chad", L"TD", TrNoop(L"Chad")},
    {L"kenya", L"KE", TrNoop(L"Kenya")},
    {L"nigeria", L"NG", TrNoop(L"Nigeria")},
    {L"somalia", L"SO", TrNoop(L"Somalia")},
};

// Remote list locations: Free-TV on GitHub (raw files) and the iptv-org generated site. kCacheLimit (16 MiB) bounds
// both what is written to and read from the cache, so a corrupt or hostile response cannot fill the disk or memory.
constexpr wchar_t kBase[] = L"https://raw.githubusercontent.com/Free-TV/IPTV/master/";
constexpr wchar_t kIptvOrg[] = L"https://iptv-org.github.io/iptv/";
constexpr size_t kCacheLimit = 16u << 20;

// Cache directory override (tests) and its lock; the default is resolved lazily in CacheFile.
std::mutex g_mutex;
std::filesystem::path g_directory;

// The slug becomes a file name, so only lowercase letters and underscores are accepted: nothing that could escape the
// cache directory (separators, dots) gets through. An empty slug stands for the list of every country (all.m3u8).
// `subfolder` empty: the copies read from Free-TV; "Checked": the updated lists.
std::filesystem::path CacheFile(std::wstring_view slug, const wchar_t* subfolder = nullptr) {
    const bool valid = std::all_of(slug.begin(), slug.end(), [](wchar_t c) { return (c >= L'a' && c <= L'z') || c == L'_'; });
    if (!valid) return {};
    std::filesystem::path directory;
    {
        std::lock_guard lock(g_mutex);
        directory = g_directory;
    }
    if (directory.empty()) {
        PWSTR local = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local)))
            directory = std::filesystem::path(local) / L"MaximusAudio" / L"Iptv";
        CoTaskMemFree(local);
    }
    if (directory.empty()) return {};
    if (subfolder) directory /= subfolder;
    return directory / ((slug.empty() ? std::wstring(L"all") : std::wstring(slug)) + L".m3u8");
}

// Atomic write: the bytes go to a .tmp sibling first and replace the old copy with a single rename, so a crash or a
// full disk never leaves a truncated list. Empty or oversized data is refused.
bool WriteCopy(const std::filesystem::path& file, std::string_view bytes) {
    if (file.empty() || bytes.empty() || bytes.size() > kCacheLimit) return false;
    std::error_code error;
    std::filesystem::create_directories(file.parent_path(), error);
    if (error) return false;
    std::filesystem::path temporary = file;
    temporary += L".tmp"; // a half-written copy never replaces the previous one
    const HANDLE handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool complete = WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(handle);
    if (complete && MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(temporary.c_str());
    return false;
}

// Reads a whole cached file (1 byte to the 16 MiB limit); `written` optionally receives the last-write time, which
// tells how old an updated list is. Any failure leaves `bytes` empty and returns false.
bool ReadCopy(const std::filesystem::path& file, std::string& bytes, FILETIME* written) {
    bytes.clear();
    if (file.empty()) return false;
    const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool complete = false;
    if (GetFileSizeEx(handle, &size) && size.QuadPart > 0 && static_cast<unsigned long long>(size.QuadPart) <= kCacheLimit) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        complete = ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) && read == bytes.size();
    }
    if (complete && written && !GetFileTime(handle, nullptr, nullptr, written)) complete = false;
    CloseHandle(handle);
    if (!complete) bytes.clear();
    return complete;
}

// True when the bracket text is exactly the expected annotation (case-insensitive), not merely part of a longer one.
bool Annotation(std::wstring_view text, std::wstring_view expected) {
    return text.size() == expected.size() && ContainsNoCase(text, expected);
}

// "720p", "1080i": the resolution iptv-org appends in parentheses.
bool Resolution(std::wstring_view text) {
    if (text.size() < 4 || text.size() > 5 || (text.back() != L'p' && text.back() != L'i')) return false;
    return std::all_of(text.begin(), text.end() - 1, [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

} // namespace

std::span<const Country> Countries() { return kCountries; }
std::span<const Topic> Topics() { return kTopics; }

const Country* FindCountry(std::wstring_view slug) {
    const auto found = std::find_if(std::begin(kCountries), std::end(kCountries), [&](const Country& c) { return slug == c.slug; });
    return found == std::end(kCountries) ? nullptr : &*found;
}

const Country* CountryByCode(std::wstring_view code) {
    const std::wstring wanted = ToLower(code);
    const auto found = std::find_if(std::begin(kCountries), std::end(kCountries),
                                    [&](const Country& c) { return wanted == ToLower(c.code); });
    return found == std::end(kCountries) ? nullptr : &*found;
}

// Region detection: the Windows home location (geo id, ISO2 code) first; if it is unavailable the country part of
// the user locale name (for example the part after the last dash of a language-region tag) is tried.
const Country* HomeCountry() {
    wchar_t code[8]{};
    const GEOID home = GetUserGeoID(GEOCLASS_NATION);
    if (home != GEOID_NOT_AVAILABLE && GetGeoInfoW(home, GEO_ISO2, code, static_cast<int>(std::size(code)), 0))
        if (const Country* country = CountryByCode(code)) return country;
    wchar_t locale[LOCALE_NAME_MAX_LENGTH]{};
    if (GetUserDefaultLocaleName(locale, static_cast<int>(std::size(locale))))
        if (const wchar_t* dash = wcsrchr(locale, L'-')) return CountryByCode(dash + 1);
    return nullptr;
}

// An empty slug is the combined list of every country; otherwise the per-country or per-topic playlist file.
std::wstring ListUrl(std::wstring_view slug) {
    if (slug.empty()) return std::wstring(kBase) + L"playlist.m3u8";
    return std::wstring(kBase) + L"playlists/playlist_" + std::wstring(slug) + L".m3u8";
}

std::wstring IptvOrgUrl(std::wstring_view path) { return std::wstring(kIptvOrg) + std::wstring(path); }

// Order matters: the Free-TV list comes first, so a channel present in both projects keeps the Free-TV entry. For a
// country the iptv-org list is optional (a 404 is not an error); for a topic only one category of the language list
// is merged. The combined all-countries list is Free-TV only (the iptv-org counterpart is far too large to test).
std::vector<Source> Sources(std::wstring_view slug) {
    std::vector<Source> sources{{.url = ListUrl(slug)}};
    if (slug.empty()) return sources;
    if (const Country* country = FindCountry(slug)) {
        sources.front().dropGroup = true;
        std::wstring code = ToLower(country->code);
        if (code == L"gb") code = L"uk"; // the iptv-org name of the United Kingdom list
        sources.push_back({.url = IptvOrgUrl(L"countries/" + code + L".m3u"), .optional = true});
        return sources;
    }
    const auto topic = std::find_if(std::begin(kTopics), std::end(kTopics), [&](const Topic& t) { return slug == t.slug; });
    if (topic != std::end(kTopics) && topic->language)
        sources.push_back({.url = IptvOrgUrl(std::wstring(L"languages/") + topic->language + L".m3u"), .category = topic->category});
    return sources;
}

// Peels markers off the END of a title, repeatedly: Free-TV uses single circled letters (U+24B6 to U+24E9), iptv-org
// uses a resolution in round brackets and annotations in square brackets. Parsing stops at the first suffix that is
// not a known marker, so a real title ending in brackets is left alone. Whatever remains is the channel name.
Channel Describe(std::wstring_view title) {
    Channel channel;
    std::wstring_view rest = title;
    for (;;) {
        while (!rest.empty() && (rest.back() == L' ' || rest.back() == L'\t')) rest.remove_suffix(1);
        if (rest.empty()) break;
        const wchar_t last = rest.back();
        // Circled S, G, Y and D: standard definition, geo-blocked, YouTube and Dailymotion.
        if (last >= L'\u24B6' && last <= L'\u24E9') { // circled letters
            switch (last) {
            case L'\u24C8': channel.sd = true; break;
            case L'\u24BC': channel.geoBlocked = true; break;
            case L'\u24CE': channel.youtube = true; break;
            case L'\u24B9': channel.dailymotion = true; break;
            default: break; // a marker added later by the project
            }
            rest.remove_suffix(1);
            continue;
        }
        if (last != L']' && last != L')') break;
        const size_t open = rest.find_last_of(last == L']' ? L'[' : L'(');
        if (open == std::wstring_view::npos || open == 0) break;
        const std::wstring_view inside = rest.substr(open + 1, rest.size() - open - 2);
        if (last == L')') {
            if (!Resolution(inside)) break;
        } else if (Annotation(inside, L"Geo-blocked")) channel.geoBlocked = true;
        else if (Annotation(inside, L"Not 24/7")) channel.partTime = true;
        else break;
        rest = rest.substr(0, open);
    }
    channel.name = rest.empty() ? std::wstring(title) : std::wstring(rest);
    return channel;
}

// Overrides the default cache directory (tests use a scratch folder); safe to call from any thread.
void SetCacheDirectory(std::filesystem::path directory) {
    std::lock_guard lock(g_mutex);
    g_directory = std::move(directory);
}

bool WriteCache(std::wstring_view slug, std::string_view bytes) { return WriteCopy(CacheFile(slug), bytes); }

bool ReadCache(std::wstring_view slug, std::string& bytes) { return ReadCopy(CacheFile(slug), bytes, nullptr); }

// A list added by the user has a link instead of a slug, so its cache file name is derived from it: a 64-bit FNV-1a
// hash over the UTF-16 bytes of the link, rendered as 14 letters (26^14 exceeds 2^64, so the whole hash fits).
// FNV-1a of the address, in letters: a file name without the characters a link may hold.
std::wstring CheckedName(std::wstring_view link) {
    unsigned long long hash = 14695981039346656037ull;
    for (const wchar_t c : link)
        for (const int shift : {0, 8}) {
            hash ^= (static_cast<unsigned>(c) >> shift) & 0xFFu;
            hash *= 1099511628211ull;
        }
    std::wstring name = L"user_";
    for (int i = 0; i < 14; ++i, hash /= 26) name += static_cast<wchar_t>(L'a' + hash % 26); // 26^14 > 2^64
    return name;
}

bool WriteChecked(std::wstring_view name, std::string_view bytes) { return WriteCopy(CacheFile(name, L"Checked"), bytes); }

bool ReadChecked(std::wstring_view name, std::string& bytes, FILETIME* written) {
    return ReadCopy(CacheFile(name, L"Checked"), bytes, written);
}

void RemoveChecked(std::wstring_view name) {
    if (const std::filesystem::path file = CacheFile(name, L"Checked"); !file.empty()) DeleteFileW(file.c_str());
}

} // namespace maximus_studio::iptv
