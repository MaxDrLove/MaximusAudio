// Implementation of the free-proxy pool described in ProxyPool.h: it parses the public proxy lists (untrusted text and
// JSON), keeps a bounded pool of proxies that passed a live check, stores that pool in %LOCALAPPDATA%, and hands out
// connection permits so that at most 16 connections go through free proxies at once.
//
// Threading: Refresh runs on a worker thread of the caller and starts its own test threads; Pick, Report, Working and
// the permits can be called from any thread (the relay, the player). The pool and the permit counters are guarded
// by mutexes defined in this file.
//
// The file is organised in sections: countries, addresses, list parsing, JSON, storage, the pool, the connection
// budget, the checks and the refresh.
#include "ProxyPool.h"

#include <bcrypt.h>
#include <shlobj.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace maximus_studio::proxy {
namespace {

// Limits that keep every parse bounded whatever the lists contain: a line, one JSON record and the number of records,
// the depth of the JSON, the pool size, the size of the stored files, and the age after which a stored proxy is dropped
// (7 days). A listing is reused for 5 minutes, and a proxy is dropped after 3 consecutive failures.
constexpr wchar_t kPlayerKey[] = L"Software\\MaximusAudio\\Player";
constexpr wchar_t kEnabledValue[] = L"ProxyFallback";
constexpr size_t kMaxLine = 512;       // a longer line is read up to there: no address needs more
constexpr size_t kMaxRecord = 16u << 10; // JSON record (one proxy) handed to the JSON parser
constexpr size_t kMaxRecords = 200000;
constexpr int kMaxJsonDepth = 64;
constexpr size_t kMaxPool = 300;
constexpr size_t kMaxStored = 1000;      // entries read from a file
constexpr size_t kMaxFileBytes = 2u << 20;
constexpr ULONGLONG kMaxAgeSeconds = 7ull * 24 * 3600;
constexpr ULONGLONG kListCacheSeconds = 300;
constexpr int kMaxFailures = 3;
constexpr size_t kMaxCountryChars = 40;

// -1: use the registry value; 0 or 1: forced by SetEnabledForTests.
std::atomic<int> g_enabledOverride{-1};

// ---- Countries ---------------------------------------------------------------------------------------------------
struct CountryName {
    const char* code;
    const char* name;
};
// ISO 3166-1 alpha-2, English short names: the lists name the country of a proxy by code or by name.
constexpr CountryName kCountryNames[] = {
    {"AD", "Andorra"}, {"AE", "United Arab Emirates"}, {"AF", "Afghanistan"}, {"AG", "Antigua and Barbuda"},
    {"AI", "Anguilla"}, {"AL", "Albania"}, {"AM", "Armenia"}, {"AO", "Angola"}, {"AQ", "Antarctica"},
    {"AR", "Argentina"}, {"AS", "American Samoa"}, {"AT", "Austria"}, {"AU", "Australia"}, {"AW", "Aruba"},
    {"AX", "Aland Islands"}, {"AZ", "Azerbaijan"}, {"BA", "Bosnia and Herzegovina"}, {"BB", "Barbados"},
    {"BD", "Bangladesh"}, {"BE", "Belgium"}, {"BF", "Burkina Faso"}, {"BG", "Bulgaria"}, {"BH", "Bahrain"},
    {"BI", "Burundi"}, {"BJ", "Benin"}, {"BL", "Saint Barthelemy"}, {"BM", "Bermuda"}, {"BN", "Brunei"},
    {"BO", "Bolivia"}, {"BQ", "Bonaire"}, {"BR", "Brazil"}, {"BS", "Bahamas"}, {"BT", "Bhutan"},
    {"BV", "Bouvet Island"}, {"BW", "Botswana"}, {"BY", "Belarus"}, {"BZ", "Belize"}, {"CA", "Canada"},
    {"CC", "Cocos Islands"}, {"CD", "Democratic Republic of the Congo"}, {"CF", "Central African Republic"},
    {"CG", "Republic of the Congo"}, {"CH", "Switzerland"}, {"CI", "Ivory Coast"}, {"CK", "Cook Islands"},
    {"CL", "Chile"}, {"CM", "Cameroon"}, {"CN", "China"}, {"CO", "Colombia"}, {"CR", "Costa Rica"},
    {"CU", "Cuba"}, {"CV", "Cape Verde"}, {"CW", "Curacao"}, {"CX", "Christmas Island"}, {"CY", "Cyprus"},
    {"CZ", "Czechia"}, {"DE", "Germany"}, {"DJ", "Djibouti"}, {"DK", "Denmark"}, {"DM", "Dominica"},
    {"DO", "Dominican Republic"}, {"DZ", "Algeria"}, {"EC", "Ecuador"}, {"EE", "Estonia"}, {"EG", "Egypt"},
    {"EH", "Western Sahara"}, {"ER", "Eritrea"}, {"ES", "Spain"}, {"ET", "Ethiopia"}, {"FI", "Finland"},
    {"FJ", "Fiji"}, {"FK", "Falkland Islands"}, {"FM", "Micronesia"}, {"FO", "Faroe Islands"}, {"FR", "France"},
    {"GA", "Gabon"}, {"GB", "United Kingdom"}, {"GD", "Grenada"}, {"GE", "Georgia"}, {"GF", "French Guiana"},
    {"GG", "Guernsey"}, {"GH", "Ghana"}, {"GI", "Gibraltar"}, {"GL", "Greenland"}, {"GM", "Gambia"},
    {"GN", "Guinea"}, {"GP", "Guadeloupe"}, {"GQ", "Equatorial Guinea"}, {"GR", "Greece"},
    {"GS", "South Georgia"}, {"GT", "Guatemala"}, {"GU", "Guam"}, {"GW", "Guinea-Bissau"}, {"GY", "Guyana"},
    {"HK", "Hong Kong"}, {"HM", "Heard Island"}, {"HN", "Honduras"}, {"HR", "Croatia"}, {"HT", "Haiti"},
    {"HU", "Hungary"}, {"ID", "Indonesia"}, {"IE", "Ireland"}, {"IL", "Israel"}, {"IM", "Isle of Man"},
    {"IN", "India"}, {"IO", "British Indian Ocean Territory"}, {"IQ", "Iraq"}, {"IR", "Iran"}, {"IS", "Iceland"},
    {"IT", "Italy"}, {"JE", "Jersey"}, {"JM", "Jamaica"}, {"JO", "Jordan"}, {"JP", "Japan"}, {"KE", "Kenya"},
    {"KG", "Kyrgyzstan"}, {"KH", "Cambodia"}, {"KI", "Kiribati"}, {"KM", "Comoros"},
    {"KN", "Saint Kitts and Nevis"}, {"KP", "North Korea"}, {"KR", "South Korea"}, {"KW", "Kuwait"},
    {"KY", "Cayman Islands"}, {"KZ", "Kazakhstan"}, {"LA", "Laos"}, {"LB", "Lebanon"}, {"LC", "Saint Lucia"},
    {"LI", "Liechtenstein"}, {"LK", "Sri Lanka"}, {"LR", "Liberia"}, {"LS", "Lesotho"}, {"LT", "Lithuania"},
    {"LU", "Luxembourg"}, {"LV", "Latvia"}, {"LY", "Libya"}, {"MA", "Morocco"}, {"MC", "Monaco"},
    {"MD", "Moldova"}, {"ME", "Montenegro"}, {"MF", "Saint Martin"}, {"MG", "Madagascar"},
    {"MH", "Marshall Islands"}, {"MK", "North Macedonia"}, {"ML", "Mali"}, {"MM", "Myanmar"}, {"MN", "Mongolia"},
    {"MO", "Macao"}, {"MP", "Northern Mariana Islands"}, {"MQ", "Martinique"}, {"MR", "Mauritania"},
    {"MS", "Montserrat"}, {"MT", "Malta"}, {"MU", "Mauritius"}, {"MV", "Maldives"}, {"MW", "Malawi"},
    {"MX", "Mexico"}, {"MY", "Malaysia"}, {"MZ", "Mozambique"}, {"NA", "Namibia"}, {"NC", "New Caledonia"},
    {"NE", "Niger"}, {"NF", "Norfolk Island"}, {"NG", "Nigeria"}, {"NI", "Nicaragua"}, {"NL", "Netherlands"},
    {"NO", "Norway"}, {"NP", "Nepal"}, {"NR", "Nauru"}, {"NU", "Niue"}, {"NZ", "New Zealand"}, {"OM", "Oman"},
    {"PA", "Panama"}, {"PE", "Peru"}, {"PF", "French Polynesia"}, {"PG", "Papua New Guinea"},
    {"PH", "Philippines"}, {"PK", "Pakistan"}, {"PL", "Poland"}, {"PM", "Saint Pierre and Miquelon"},
    {"PN", "Pitcairn"}, {"PR", "Puerto Rico"}, {"PS", "Palestine"}, {"PT", "Portugal"}, {"PW", "Palau"},
    {"PY", "Paraguay"}, {"QA", "Qatar"}, {"RE", "Reunion"}, {"RO", "Romania"}, {"RS", "Serbia"},
    {"RU", "Russia"}, {"RW", "Rwanda"}, {"SA", "Saudi Arabia"}, {"SB", "Solomon Islands"}, {"SC", "Seychelles"},
    {"SD", "Sudan"}, {"SE", "Sweden"}, {"SG", "Singapore"}, {"SH", "Saint Helena"}, {"SI", "Slovenia"},
    {"SJ", "Svalbard and Jan Mayen"}, {"SK", "Slovakia"}, {"SL", "Sierra Leone"}, {"SM", "San Marino"},
    {"SN", "Senegal"}, {"SO", "Somalia"}, {"SR", "Suriname"}, {"SS", "South Sudan"},
    {"ST", "Sao Tome and Principe"}, {"SV", "El Salvador"}, {"SX", "Sint Maarten"}, {"SY", "Syria"},
    {"SZ", "Eswatini"}, {"TC", "Turks and Caicos Islands"}, {"TD", "Chad"}, {"TF", "French Southern Territories"},
    {"TG", "Togo"}, {"TH", "Thailand"}, {"TJ", "Tajikistan"}, {"TK", "Tokelau"}, {"TL", "Timor-Leste"},
    {"TM", "Turkmenistan"}, {"TN", "Tunisia"}, {"TO", "Tonga"}, {"TR", "Turkey"}, {"TT", "Trinidad and Tobago"},
    {"TV", "Tuvalu"}, {"TW", "Taiwan"}, {"TZ", "Tanzania"}, {"UA", "Ukraine"}, {"UG", "Uganda"},
    {"UM", "US Minor Outlying Islands"}, {"US", "United States"}, {"UY", "Uruguay"}, {"UZ", "Uzbekistan"},
    {"VA", "Vatican City"}, {"VC", "Saint Vincent and the Grenadines"}, {"VE", "Venezuela"},
    {"VG", "British Virgin Islands"}, {"VI", "US Virgin Islands"}, {"VN", "Vietnam"}, {"VU", "Vanuatu"},
    {"WF", "Wallis and Futuna"}, {"WS", "Samoa"}, {"XK", "Kosovo"}, {"YE", "Yemen"}, {"YT", "Mayotte"},
    {"ZA", "South Africa"}, {"ZM", "Zambia"}, {"ZW", "Zimbabwe"},
};
// Other spellings met in the lists (matched without case, spaces and punctuation; accented letters are dropped).
constexpr CountryName kCountryAliases[] = {
    {"US", "USA"}, {"US", "United States of America"}, {"US", "America"}, {"GB", "UK"}, {"GB", "Great Britain"},
    {"GB", "England"}, {"GB", "Scotland"}, {"NL", "The Netherlands"}, {"NL", "Holland"}, {"RU", "Russian Federation"},
    {"KR", "Korea"}, {"KR", "Republic of Korea"}, {"KR", "Korea, Republic of"}, {"KR", "Korea (South)"},
    {"KP", "Korea, Democratic People's Republic of"}, {"CZ", "Czech Republic"}, {"VN", "Viet Nam"},
    {"TR", "Turkiye"}, {"TR", "T\xC3\xBCrkiye"}, {"IR", "Iran, Islamic Republic of"}, {"IR", "Islamic Republic of Iran"},
    {"SY", "Syrian Arab Republic"}, {"LA", "Lao People's Democratic Republic"}, {"MD", "Republic of Moldova"},
    {"MD", "Moldova, Republic of"}, {"TZ", "Tanzania, United Republic of"}, {"VE", "Venezuela, Bolivarian Republic of"},
    {"BO", "Bolivia, Plurinational State of"}, {"HK", "Hong Kong SAR"}, {"HK", "Hong Kong SAR China"},
    {"TW", "Taiwan, Province of China"}, {"MO", "Macau"}, {"MO", "Macao SAR"}, {"CI", "Cote d'Ivoire"},
    {"CI", "C\xC3\xB4te d'Ivoire"}, {"CV", "Cabo Verde"}, {"MM", "Burma"}, {"SZ", "Swaziland"},
    {"MK", "Macedonia"}, {"VA", "Vatican"}, {"VA", "Holy See"}, {"BN", "Brunei Darussalam"},
    {"PS", "Palestinian Territory"}, {"PS", "State of Palestine"}, {"CD", "DR Congo"},
    {"CD", "Congo, The Democratic Republic of the"}, {"CD", "Congo-Kinshasa"}, {"CG", "Congo"},
    {"CG", "Congo-Brazzaville"}, {"TL", "East Timor"}, {"SK", "Slovak Republic"}, {"KG", "Kyrgyz Republic"},
    {"FM", "Federated States of Micronesia"}, {"FK", "Falkland Islands (Malvinas)"}, {"CW", "Cura\xC3\xA7" "ao"},
    {"RE", "R\xC3\xA9union"}, {"AX", "\xC3\x85land Islands"}, {"SA", "KSA"}, {"AE", "UAE"},
};

// ASCII-only character helpers: the lists are arbitrary bytes, and the C library versions depend on the locale
// and misbehave on negative char values.
bool IsDigit(char c) { return c >= '0' && c <= '9'; }
bool IsAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool IsAlnum(char c) { return IsDigit(c) || IsAlpha(c); }
char Lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
char Upper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c; }
bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\v' || c == '\f'; }
bool IsSeparator(char c) { return IsSpace(c) || c == ',' || c == ';' || c == '|'; }

// Trims spaces and tabs on both sides and trailing NULs (padding at the end of a downloaded or stored file).
std::string_view Trim(std::string_view text) {
    while (!text.empty() && IsSpace(text.front())) text.remove_prefix(1);
    while (!text.empty() && (IsSpace(text.back()) || text.back() == '\0')) text.remove_suffix(1);
    return text;
}

// Only used on text that is already known to be ASCII (country names and codes, addresses).
std::wstring Widen(std::string_view ascii) { return std::wstring(ascii.begin(), ascii.end()); }

// Lookup key of a country name: lower case letters and digits only, so spelling, spaces and punctuation do not matter.
std::string NameKey(std::string_view name) {
    std::string key;
    for (const char c : name)
        if (IsAlnum(c)) key += Lower(c);
    return key;
}

// Name key (and alias key) to ISO code, built once on first use; the first entry wins when two names collide.
const std::unordered_map<std::string, const char*>& CountryIndex() {
    static const auto index = [] {
        std::unordered_map<std::string, const char*> map;
        for (const CountryName& country : kCountryNames) map.emplace(NameKey(country.name), country.code);
        for (const CountryName& alias : kCountryAliases) map.emplace(NameKey(alias.name), alias.code);
        return map;
    }();
    return index;
}

// True for a two-letter code that is in the country table.
bool KnownCode(std::string_view code) {
    static const auto codes = [] {
        std::unordered_set<std::string> set;
        for (const CountryName& country : kCountryNames) set.emplace(country.code);
        return set;
    }();
    return code.size() == 2 && codes.count(std::string(code)) != 0;
}

// An ISO code (any case), or the name of a country in one of the spellings above; a name that is not known is kept as
// written. Empty when there is nothing usable ("unknown", "-", ...).
std::wstring NormalizeCountry(std::string_view raw) {
    raw = Trim(raw);
    if (raw.empty() || raw.size() > kMaxCountryChars) return {};
    if (raw.size() == 2) {
        std::string code{Upper(raw[0]), Upper(raw[1])};
        if (code == "UK") code = "GB";
        return KnownCode(code) ? Widen(code) : std::wstring();
    }
    const std::string key = NameKey(raw);
    if (key.empty() || key == "unknown" || key == "none" || key == "na" || key == "null" || key == "other") return {};
    const auto found = CountryIndex().find(key);
    if (found != CountryIndex().end()) return Widen(found->second);
    for (const char c : raw) // a name that is not in the table is kept as written, as plain text only
        if (!(IsAlpha(c) || c == ' ' || c == '.' || c == ',' || c == '\'' || c == '(' || c == ')' || c == '-')) return {};
    return Widen(raw);
}

// "ip:port:Country name": the rest of the line after the port. Anything that is not a name (more fields, digits,
// credentials) gives no country.
std::wstring CountryFromName(std::string_view rest) {
    rest = Trim(rest);
    if (rest.empty() || rest.size() > kMaxCountryChars || !IsAlpha(rest.front())) return {};
    for (const char c : rest) {
        const bool allowed = IsAlpha(c) || c == ' ' || c == '.' || c == ',' || c == '\'' || c == '(' || c == ')' ||
                             c == '-' || static_cast<unsigned char>(c) >= 0x80;
        if (!allowed) return {};
    }
    return NormalizeCountry(rest);
}

// "ip port US ..." or "ip:port US-H-S+": the first column after the port, when it is an upper-case ISO code.
std::wstring CountryFromColumn(std::string_view rest) {
    size_t start = 0;
    while (start < rest.size() && IsSeparator(rest[start])) ++start;
    size_t end = start;
    while (end < rest.size() && !IsSeparator(rest[end])) ++end;
    const std::string_view token = rest.substr(start, end - start);
    const bool code = token.size() >= 2 && token[0] >= 'A' && token[0] <= 'Z' && token[1] >= 'A' && token[1] <= 'Z' &&
                      (token.size() == 2 || token[2] == '-');
    return code ? NormalizeCountry(token.substr(0, 2)) : std::wstring();
}

// ---- Addresses ---------------------------------------------------------------------------------------------------
// 64-bit finalizer of MurmurHash3 (fmix64): spreads the bits of the key so that consecutive addresses do not collide.
uint64_t Mix(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

// Random per-process seed from the system generator; the tick count is only a fallback if that fails.
uint64_t HashSeed() {
    static const uint64_t seed = [] {
        uint64_t value = 0;
        if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&value), sizeof(value), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
            value = GetTickCount64() * 0x9E3779B97F4A7C15ull;
        return value;
    }();
    return seed;
}

// The hash of the tables below is seeded per process: a list cannot be built to make every address collide.
struct KeyHash {
    size_t operator()(uint64_t key) const noexcept { return static_cast<size_t>(Mix(key ^ HashSeed())); }
};

// "a.b.c.d" in canonical form: four decimal parts of one to three digits, no leading zero, nothing else.
// Reads one dotted-quad at `pos` and advances it. At most four digits are consumed per part so that a long run of
// digits cannot overflow; the checks that follow reject anything but a canonical address.
bool ReadIPv4(std::string_view text, size_t& pos, uint32_t& ip) {
    uint32_t value = 0;
    size_t p = pos;
    for (int part = 0; part < 4; ++part) {
        if (part > 0) {
            if (p >= text.size() || text[p] != '.') return false;
            ++p;
        }
        const size_t start = p;
        unsigned octet = 0;
        while (p < text.size() && IsDigit(text[p]) && p - start < 4) octet = octet * 10 + static_cast<unsigned>(text[p++] - '0');
        const size_t digits = p - start;
        if (digits == 0 || digits > 3 || octet > 255 || (digits > 1 && text[start] == '0')) return false;
        value = (value << 8) | octet;
    }
    if (p < text.size() && text[p] == '.') return false; // five parts
    ip = value;
    pos = p;
    return true;
}

// A port is 1..65535 written with at most five digits; zero is rejected.
bool ReadPort(std::string_view text, size_t& pos, unsigned& port) {
    size_t p = pos;
    unsigned value = 0;
    size_t digits = 0;
    while (p < text.size() && IsDigit(text[p])) {
        if (++digits > 5) return false;
        value = value * 10 + static_cast<unsigned>(text[p++] - '0');
    }
    if (digits == 0 || value == 0 || value > 65535) return false;
    port = value;
    pos = p;
    return true;
}

// A candidate is only accepted on a public address and a port that is not a well-known non-HTTP service, so the pool
// cannot be pointed at the local network or at such services.
bool Usable(uint32_t ip, unsigned port) { return net::IsPublicIPv4(ip) && port >= 1 && port <= 65535 && !net::IsServicePort(port); }

// Address and port packed in one 64-bit key (address in the high 32 bits, port in the low 16).
uint64_t KeyOf(uint32_t ip, unsigned port) { return (static_cast<uint64_t>(ip) << 16) | port; }

std::wstring FormatAddress(uint32_t ip, unsigned port) {
    wchar_t text[32];
    swprintf_s(text, L"%u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u, port);
    return text;
}

// "a.b.c.d:port" exactly as FormatAddress writes it (no leading zero), public address, usable port.
bool ParseAddress(std::wstring_view address, uint32_t& ip, unsigned& port) {
    if (address.size() < 9 || address.size() > 21) return false;
    std::string text;
    for (const wchar_t c : address) {
        if (c < 0x21 || c > 0x7E) return false;
        text += static_cast<char>(c);
    }
    size_t pos = 0;
    if (!ReadIPv4(text, pos, ip) || pos >= text.size() || text[pos] != ':') return false;
    ++pos;
    if (text[pos] == '0') return false;
    return ReadPort(text, pos, port) && pos == text.size() && Usable(ip, port);
}

// ---- Parsing -----------------------------------------------------------------------------------------------------
// What one list line yielded: the endpoint, the protocol (from a scheme when there is one) and a country when known.
struct Parsed {
    uint32_t ip = 0;
    unsigned port = 0;
    Protocol protocol = Protocol::Http;
    bool scheme = false;
    std::wstring country;
};

// One address: [scheme://]ip(:|space)port[:Country name | /path | columns...]. False for anything else.
// The country comes from a name after a second colon, from a column after the port, or is absent (a path or query
// after the port means a URL). A scheme other than http, https, socks4(a), socks5(h) or socks invalidates the line.
bool ParseEndpoint(std::string_view line, Parsed& out) {
    size_t pos = 0;
    size_t i = 0;
    while (i < line.size() && i < 12 && IsAlnum(line[i])) ++i;
    if (i > 0 && i + 3 <= line.size() && line.compare(i, 3, "://") == 0) {
        std::string scheme;
        for (size_t k = 0; k < i; ++k) scheme += Lower(line[k]);
        if (scheme == "http") out.protocol = Protocol::Http;
        else if (scheme == "https") out.protocol = Protocol::Https;
        else if (scheme == "socks4" || scheme == "socks4a") out.protocol = Protocol::Socks4;
        else if (scheme == "socks5" || scheme == "socks5h" || scheme == "socks") out.protocol = Protocol::Socks5;
        else return false;
        out.scheme = true;
        pos = i + 3;
    }
    if (!ReadIPv4(line, pos, out.ip) || pos >= line.size()) return false;
    if (line[pos] == ':') {
        ++pos;
    } else if (IsSeparator(line[pos])) {
        while (pos < line.size() && IsSeparator(line[pos])) ++pos;
    } else {
        return false;
    }
    if (!ReadPort(line, pos, out.port) || !Usable(out.ip, out.port)) return false;
    if (pos < line.size()) {
        const char c = line[pos];
        if (c == ':') out.country = CountryFromName(line.substr(pos + 1));
        else if (c == '/' || c == '?') out.country.clear();
        else if (IsSeparator(c)) out.country = CountryFromColumn(line.substr(pos));
        else return false;
    }
    return true;
}

// Collects candidates without duplicates up to a limit. The index maps address+port to a slot in the list, so a
// repeated address only completes the missing country of the first entry. KeyHash is seeded: see above.
class Collector {
public:
    explicit Collector(size_t limit) : limit_(limit) {}
    bool Full() const { return list_.size() >= limit_; }
    bool Empty() const { return list_.empty(); }
    void Add(const Parsed& parsed) {
        if (Full()) return;
        const auto [slot, inserted] = index_.try_emplace(KeyOf(parsed.ip, parsed.port), static_cast<uint32_t>(list_.size()));
        if (!inserted) {
            Candidate& known = list_[slot->second];
            if (known.country.empty()) known.country = parsed.country; // the first country seen wins
            return;
        }
        list_.push_back({FormatAddress(parsed.ip, parsed.port), parsed.country, parsed.protocol});
    }
    std::vector<Candidate> Take() { return std::move(list_); }

private:
    size_t limit_;
    std::vector<Candidate> list_;
    std::unordered_map<uint64_t, uint32_t, KeyHash> index_;
};

// Start of a comment: '#' anywhere, "//" at the start or after a blank (not the one of "http://"), ';' at the start.
size_t CommentStart(std::string_view line) {
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '#') return i;
        if (c == ';' && i == 0) return 0;
        if (c == '/' && i + 1 < line.size() && line[i + 1] == '/' && (i == 0 || IsSpace(line[i - 1]))) return i;
    }
    return std::string_view::npos;
}

// A line without its comment and blank margins is parsed as one endpoint; anything else is ignored silently.
void ParseLine(std::string_view line, Collector& collector) {
    line = Trim(line);
    const size_t comment = CommentStart(line);
    if (comment != std::string_view::npos) line = Trim(line.substr(0, comment));
    if (line.empty()) return;
    Parsed parsed;
    if (ParseEndpoint(line, parsed)) collector.Add(parsed);
}

// Splits on CR, LF or CRLF without copying; a line longer than kMaxLine is cut so a huge single line costs nothing.
void ParseText(std::string_view text, Collector& collector) {
    size_t pos = 0;
    while (pos < text.size() && !collector.Full()) {
        size_t end = text.find_first_of("\r\n", pos);
        if (end == std::string_view::npos) end = text.size();
        ParseLine(text.substr(pos, std::min(end - pos, kMaxLine)), collector);
        pos = end + 1;
    }
}

// JSON: the records are the objects that are elements of an array (the array of proxifly, the "data" of geonode). They
// are cut out with a scanner that knows strings and nesting, and parsed one by one: the memory and the time stay
// proportional to the text whatever its shape (a million "[" or a 50 MB array of numbers cost no more than a text).
size_t SkipString(std::string_view text, size_t quote) {
    size_t i = quote + 1;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '\\') {
            i += 2;
            continue;
        }
        if (c == '"') return i + 1;
        ++i;
    }
    return text.size();
}

// One past the end of the object that starts at `start`, within kMaxRecord bytes; npos if there is none (cut text).
size_t RecordEnd(std::string_view text, size_t start) {
    const std::string_view window = text.substr(0, std::min(text.size(), start + kMaxRecord));
    int depth = 0;
    for (size_t i = start; i < window.size(); ++i) {
        const char c = window[i];
        if (c == '"') {
            const size_t next = SkipString(window, i);
            if (next >= window.size()) return std::string_view::npos;
            i = next - 1;
        } else if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            if (--depth == 0) return i + 1;
        }
    }
    return std::string_view::npos;
}

// Maps one JSON record to a candidate. Known shapes: proxifly (a proxy member with a scheme, a protocol and a
// geolocation object) and geonode (ip or host, port as text or number, protocols array, country code).
void AddJsonRecord(Collector& collector, const net::JsonValue& record) {
    if (record.kind != net::JsonValue::Kind::Object) return;
    std::string text = net::WideToUtf8(record.String(L"proxy"));
    if (text.empty()) {
        std::wstring host = record.String(L"ip");
        if (host.empty()) host = record.String(L"host");
        std::string port = net::WideToUtf8(record.String(L"port"));
        if (const net::JsonValue* number = record.Find(L"port"); port.empty() && number && number->kind == net::JsonValue::Kind::Number &&
                                                              number->number >= 0 && number->number <= 65535)
            port = std::to_string(static_cast<int>(number->number));
        if (host.empty() || host.size() > 45 || port.empty() || port.size() > 5) return;
        text = net::WideToUtf8(host) + ':' + port;
    }
    if (text.size() > kMaxLine) return;
    Parsed parsed;
    if (!ParseEndpoint(text, parsed)) return;
    if (!parsed.scheme) {
        // protocol: "http", or protocols: ["http", "https"] / ["socks4", "socks5"]; the scheme of "proxy" wins when present
        auto classify = [&](const std::wstring& name) {
            if (name == L"http" || name == L"https") return Protocol::Http;
            if (name == L"socks4" || name == L"socks4a") return Protocol::Socks4;
            if (name == L"socks5" || name == L"socks5h" || name == L"socks") return Protocol::Socks5;
            return Protocol::Http;
        };
        if (const net::JsonValue* list = record.Find(L"protocols"); list && list->kind == net::JsonValue::Kind::Array &&
                                                                    !list->items.empty()) {
            parsed.protocol = Protocol::Socks5;
            for (const net::JsonValue& item : list->items) {
                if (item.kind != net::JsonValue::Kind::String) continue;
                const Protocol protocol = classify(item.text);
                if (protocol == Protocol::Http) {
                    parsed.protocol = Protocol::Http;
                    break;
                }
                parsed.protocol = protocol;
            }
        } else {
            const std::wstring name = record.String(L"protocol");
            if (!name.empty()) parsed.protocol = classify(name);
        }
    }
    if (parsed.country.empty()) {
        const net::JsonValue* place = record.Find(L"geolocation");
        for (const net::JsonValue* holder : {place, &record}) {
            if (!holder) continue;
            for (const wchar_t* key : {L"country", L"country_code", L"countryCode"}) {
                const std::string value = net::WideToUtf8(holder->String(key));
                if (!value.empty() && parsed.country.empty()) parsed.country = NormalizeCountry(value);
            }
        }
    }
    collector.Add(parsed);
}

// Walks the text once, keeping a stack of the open brackets (kMaxJsonDepth deep); every object that sits directly in
// an array is cut out with RecordEnd and parsed on its own. Returns when a limit is hit rather than failing.
void ParseJsonRecords(std::string_view text, Collector& collector) {
    char stack[kMaxJsonDepth];
    int depth = 0;
    size_t records = 0;
    for (size_t i = 0; i < text.size() && !collector.Full();) {
        const char c = text[i];
        if (c == '"') {
            i = SkipString(text, i);
            continue;
        }
        if (c == '{' && depth > 0 && stack[depth - 1] == '[') {
            const size_t end = RecordEnd(text, i);
            if (end == std::string_view::npos || ++records > kMaxRecords) return;
            net::JsonValue record;
            if (net::ParseJson(text.substr(i, end - i), record, true)) AddJsonRecord(collector, record);
            i = end;
            continue;
        }
        if (c == '{' || c == '[') {
            if (depth == kMaxJsonDepth) return;
            stack[depth++] = c;
        } else if ((c == '}' || c == ']') && depth > 0) {
            --depth;
        }
        ++i;
    }
}

// A list saved as UTF-16 (the BOM tells the byte order) is reduced to ASCII; any other character becomes a question
// mark, which no address or accepted country name contains.
std::string Utf16ToAscii(std::string_view text) {
    const bool little = static_cast<unsigned char>(text[0]) == 0xFF;
    std::string out;
    out.reserve(text.size() / 2);
    for (size_t i = 2; i + 1 < text.size(); i += 2) {
        const unsigned lo = static_cast<unsigned char>(text[little ? i : i + 1]);
        const unsigned hi = static_cast<unsigned char>(text[little ? i + 1 : i]);
        out += hi == 0 && lo < 0x80 ? static_cast<char>(lo) : '?';
    }
    return out;
}

} // namespace

// ---- Opt-in ------------------------------------------------------------------------------------------------------
// The feature is opt-in: only the registry value 1 (or the test override) enables it.
bool Enabled() {
    const int forced = g_enabledOverride.load();
    if (forced >= 0) return forced != 0;
    DWORD value = 0, size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, kPlayerKey, kEnabledValue, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS &&
           value == 1;
}

void SetEnabled(bool enabled) {
    const DWORD value = enabled ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, kPlayerKey, kEnabledValue, REG_DWORD, &value, sizeof(value));
}

void SetEnabledForTests(std::optional<bool> value) { g_enabledOverride = value ? (*value ? 1 : 0) : -1; }

// ---- Candidate lists ---------------------------------------------------------------------------------------------
// Decodes the BOM (UTF-16 either way, or UTF-8), then tries JSON when the text starts with a bracket or a brace;
// when that yields nothing the text is parsed line by line as a plain list.
std::vector<Candidate> ParseList(std::string_view text, size_t limit) {
    Collector collector(std::min(limit, kMaxCandidates));
    std::string converted;
    if (text.size() >= 2 && ((static_cast<unsigned char>(text[0]) == 0xFF && static_cast<unsigned char>(text[1]) == 0xFE) ||
                             (static_cast<unsigned char>(text[0]) == 0xFE && static_cast<unsigned char>(text[1]) == 0xFF))) {
        converted = Utf16ToAscii(text);
        text = converted;
    } else if (text.size() >= 3 && text.compare(0, 3, "\xEF\xBB\xBF") == 0) {
        text.remove_prefix(3);
    }
    const size_t first = text.find_first_not_of(" \t\r\n");
    if (first != std::string_view::npos && (text[first] == '[' || text[first] == '{')) {
        ParseJsonRecords(text.substr(first), collector);
        if (!collector.Empty()) return collector.Take();
    }
    ParseText(text, collector);
    return collector.Take();
}

bool IsValidAddress(std::wstring_view address) {
    uint32_t ip = 0;
    unsigned port = 0;
    return ParseAddress(address, ip, port);
}

namespace {

// ---- Pool state and files ----------------------------------------------------------------------------------------
// Hard ceiling on one Refresh, whatever the options say.
constexpr DWORD kMaxRefreshMs = 120000;

// Candidates of the last reading of the lists, kept for kListCacheSeconds so that repeated refreshes do not hit the
// public servers again.
struct ListCache {
    std::vector<Candidate> candidates; // HTTP candidates of the last reading of the lists
    ULONGLONG fetched = 0;             // Unix time
    std::wstring country;              // preferred country of that reading
    std::vector<SourceReport> reports;
};

std::mutex g_mutex; // protects everything below
std::vector<Proxy> g_proxies;
ULONGLONG g_lastRefresh = 0;
ListCache g_lists;
std::filesystem::path g_directory; // empty: %LOCALAPPDATA%\MaximusAudio\Proxies
bool g_loaded = false;
std::atomic<bool> g_refreshing{false};

// Unix time in seconds, as stored in the files.
ULONGLONG UnixNow() { return static_cast<ULONGLONG>(std::time(nullptr)); }

// A country option is accepted only as two ASCII letters; it is returned in upper case (c & ~0x20), else empty.
std::wstring CountryOption(std::wstring_view country) {
    if (country.size() != 2) return {};
    std::wstring code;
    for (const wchar_t c : country) {
        if (!((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z'))) return {};
        code += static_cast<wchar_t>(c & ~0x20);
    }
    return code;
}

// Case-insensitive; an empty country never matches, not even another empty one.
bool SameCountry(std::wstring_view a, std::wstring_view b) {
    return !a.empty() && a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](wchar_t x, wchar_t y) {
               return towupper(x) == towupper(y);
           });
}

// The storage directory, to be called with g_mutex held (the directory can be moved by SetStorageDirectory).
std::filesystem::path DirectoryLocked() {
    if (!g_directory.empty()) return g_directory;
    std::filesystem::path directory;
    PWSTR local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local)))
        directory = std::filesystem::path(local) / L"MaximusAudio" / L"Proxies";
    CoTaskMemFree(local);
    return directory;
}

// A half-written file never replaces the previous one.
bool WriteAtomic(const std::filesystem::path& file, std::string_view bytes) {
    if (file.empty()) return false;
    std::error_code error;
    std::filesystem::create_directories(file.parent_path(), error);
    if (error) return false;
    std::filesystem::path temporary = file;
    temporary += L".tmp";
    const HANDLE handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool complete = bytes.empty() || (WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                                            written == bytes.size());
    CloseHandle(handle);
    if (complete && MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(temporary.c_str());
    return false;
}

// Reads a whole file that is at most kMaxFileBytes; a larger or unreadable file gives nothing.
bool ReadBounded(const std::filesystem::path& file, std::string& bytes) {
    bytes.clear();
    if (file.empty()) return false;
    const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool complete = false;
    if (GetFileSizeEx(handle, &size) && size.QuadPart >= 0 && static_cast<unsigned long long>(size.QuadPart) <= kMaxFileBytes) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        complete = bytes.empty() || (ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) && read == bytes.size());
    }
    CloseHandle(handle);
    if (!complete) bytes.clear();
    return complete;
}

// Strict decimal parse of at most 20 digits with no sign or space.
bool ReadNumber(std::string_view text, ULONGLONG& value) {
    if (text.empty() || text.size() > 20) return false;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc() && end == text.data() + text.size();
}

// Splits a stored line into exactly `most` fields at the most; if there would be more, the result is empty.
std::vector<std::string_view> SplitFields(std::string_view line, char separator, size_t most) {
    std::vector<std::string_view> fields;
    size_t start = 0;
    while (fields.size() < most) {
        const size_t end = line.find(separator, start);
        if (end == std::string_view::npos) {
            fields.push_back(line.substr(start));
            return fields;
        }
        fields.push_back(line.substr(start, end - start));
        start = end + 1;
    }
    fields.clear(); // more fields than expected: not one of our lines
    return fields;
}

// A country as stored: printable ASCII without tab, at most kMaxCountryChars.
std::wstring StoredCountry(std::string_view text) {
    if (text.size() > kMaxCountryChars) return {};
    for (const char c : text)
        if (c < 0x20 || c > 0x7E) return {};
    return Widen(text);
}

// What is written to disk for a country: nothing that could break a line or a field of the files.
std::string CountryField(const std::wstring& country) {
    const std::string text = net::WideToUtf8(country);
    return StoredCountry(text).empty() ? std::string() : text;
}

// Drops proxies that failed too often or whose last successful check is older than kMaxAgeSeconds.
void PruneLocked(ULONGLONG now) {
    std::erase_if(g_proxies, [now](const Proxy& p) { return p.failures >= kMaxFailures || p.checkedAt + kMaxAgeSeconds < now; });
}

// Best first: preferred country, then proxies without failures, then https capable, then lower latency, then fewer
// failures; the address is the last key so the order is deterministic.
void Rank(std::vector<Proxy>& list, std::wstring_view country) {
    std::stable_sort(list.begin(), list.end(), [country](const Proxy& a, const Proxy& b) {
        const bool aCountry = SameCountry(a.country, country), bCountry = SameCountry(b.country, country);
        if (aCountry != bCountry) return aCountry;
        if ((a.failures == 0) != (b.failures == 0)) return a.failures == 0;
        if (a.https != b.https) return a.https;
        if (a.latencyMs != b.latencyMs) return a.latencyMs < b.latencyMs;
        if (a.failures != b.failures) return a.failures < b.failures;
        return a.address < b.address;
    });
}

// Keeps the best kMaxPool proxies.
void TrimLocked() {
    if (g_proxies.size() <= kMaxPool) return;
    Rank(g_proxies, {});
    g_proxies.resize(kMaxPool);
}

// File format (proxies.txt): the header line, a refresh line with the Unix time of the last refresh, then one proxy per
// line with six tab-separated fields: address, country, https flag (0 or 1), latency in ms, Unix time of the last
// check, consecutive failures. Every value is re-validated and clamped, since the file is only trusted as far as any
// file a user could edit: invalid lines are skipped, a wrong header discards the whole file.
void ParseProxyFile(std::string_view bytes, ULONGLONG now) {
    size_t pos = 0, entries = 0;
    bool header = false;
    std::unordered_set<std::wstring> seen;
    while (pos < bytes.size() && entries <= kMaxStored) {
        size_t end = bytes.find('\n', pos);
        if (end == std::string_view::npos) end = bytes.size();
        std::string_view line = bytes.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (!header) {
            if (line != "maximus-proxies 1") return; // not our file
            header = true;
            continue;
        }
        if (line.empty() || line.size() > 300) continue;
        ULONGLONG number = 0;
        if (line.substr(0, 8) == "refresh ") {
            if (ReadNumber(line.substr(8), number)) g_lastRefresh = std::min(number, now);
            continue;
        }
        ++entries;
        const std::vector<std::string_view> fields = SplitFields(line, '\t', 6);
        if (fields.size() != 6) continue;
        Proxy proxy;
        proxy.address = Widen(fields[0]);
        uint32_t ip = 0;
        unsigned port = 0;
        ULONGLONG latency = 0, checked = 0, failures = 0;
        if (!ParseAddress(proxy.address, ip, port) || (fields[2] != "0" && fields[2] != "1") || !ReadNumber(fields[3], latency) ||
            !ReadNumber(fields[4], checked) || !ReadNumber(fields[5], failures) || !seen.insert(proxy.address).second)
            continue;
        proxy.country = StoredCountry(fields[1]);
        proxy.https = fields[2] == "1";
        proxy.latencyMs = static_cast<DWORD>(std::min<ULONGLONG>(latency, 600000));
        proxy.checkedAt = std::min(checked, now);
        proxy.failures = static_cast<int>(std::min<ULONGLONG>(failures, kMaxFailures));
        g_proxies.push_back(std::move(proxy));
    }
}

// File format (candidates.txt): a header, then fetched with the Unix time of the reading, then country with the
// preferred country (a dash when none), then one address and its country per line. The header lines are read by a
// small state machine (header is 0..3); the cache is only adopted when all three were valid.
void ParseCandidateFile(std::string_view bytes, ULONGLONG now) {
    size_t pos = 0;
    int header = 0;
    ListCache cache;
    std::unordered_set<std::wstring> seen;
    while (pos < bytes.size() && cache.candidates.size() < kMaxCandidates) {
        size_t end = bytes.find('\n', pos);
        if (end == std::string_view::npos) end = bytes.size();
        std::string_view line = bytes.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.size() > 200) {
            if (header < 3) return;
            continue;
        }
        if (header == 0) {
            if (line != "maximus-proxy-candidates 1") return;
            header = 1;
        } else if (header == 1) {
            ULONGLONG fetched = 0;
            if (line.substr(0, 8) != "fetched " || !ReadNumber(line.substr(8), fetched)) return;
            cache.fetched = std::min(fetched, now);
            header = 2;
        } else if (header == 2) {
            if (line.substr(0, 8) != "country ") return;
            const std::string_view country = line.substr(8);
            cache.country = country == "-" ? std::wstring() : StoredCountry(country);
            header = 3;
        } else {
            const std::vector<std::string_view> fields = SplitFields(line, '\t', 2);
            if (fields.size() != 2) continue;
            Candidate candidate;
            candidate.address = Widen(fields[0]);
            uint32_t ip = 0;
            unsigned port = 0;
            if (!ParseAddress(candidate.address, ip, port) || !seen.insert(candidate.address).second) continue;
            candidate.country = StoredCountry(fields[1]);
            cache.candidates.push_back(std::move(candidate));
        }
    }
    if (header == 3) g_lists = std::move(cache);
}

// Loads the pool and the cached lists from disk (called once, lazily, with g_mutex held).
void LoadLocked() {
    g_proxies.clear();
    g_lastRefresh = 0;
    g_lists = {};
    g_loaded = true;
    const std::filesystem::path directory = DirectoryLocked();
    if (directory.empty()) return;
    const ULONGLONG now = UnixNow();
    std::string bytes;
    if (ReadBounded(directory / L"proxies.txt", bytes)) {
        ParseProxyFile(bytes, now);
        PruneLocked(now);
        TrimLocked();
    }
    if (ReadBounded(directory / L"candidates.txt", bytes)) ParseCandidateFile(bytes, now);
}

void EnsureLoadedLocked() {
    if (!g_loaded) LoadLocked();
}

// Writers of the two files above; both replace the file atomically. Failures are silently ignored: the pool then
// simply starts empty next time.
void SaveProxiesLocked() {
    std::string data = "maximus-proxies 1\nrefresh " + std::to_string(g_lastRefresh) + "\n";
    for (const Proxy& p : g_proxies) {
        data += net::WideToUtf8(p.address);
        data += '\t';
        data += CountryField(p.country);
        data += '\t';
        data += p.https ? '1' : '0';
        data += '\t' + std::to_string(p.latencyMs) + '\t' + std::to_string(p.checkedAt) + '\t' + std::to_string(p.failures) + '\n';
    }
    WriteAtomic(DirectoryLocked() / L"proxies.txt", data);
}

void SaveListsLocked() {
    std::string data = "maximus-proxy-candidates 1\nfetched " + std::to_string(g_lists.fetched) + "\ncountry " +
                       (g_lists.country.empty() ? std::string("-") : net::WideToUtf8(g_lists.country)) + "\n";
    for (const Candidate& c : g_lists.candidates) data += net::WideToUtf8(c.address) + '\t' + CountryField(c.country) + '\n';
    WriteAtomic(DirectoryLocked() / L"candidates.txt", data);
}

std::vector<Proxy>::iterator FindLocked(std::wstring_view address) {
    return std::find_if(g_proxies.begin(), g_proxies.end(), [address](const Proxy& p) { return p.address == address; });
}

// The sources can be replaced by tests; the override has its own mutex because it is read outside g_mutex.
std::mutex g_sourceMutex;
std::optional<std::vector<Source>> g_sourceOverride;

std::vector<Source> ActiveSources(std::wstring_view country) {
    {
        std::lock_guard lock(g_sourceMutex);
        if (g_sourceOverride) return *g_sourceOverride;
    }
    return DefaultSources(country);
}

// Connection budget state: g_active counts held permits, g_peak the high-water mark, g_relayWaiting the relay
// requests that are waiting (they are served before checks, see AcquirePermit).
std::mutex g_permitMutex;
std::condition_variable g_permitChanged;
size_t g_active = 0;
size_t g_peak = 0;
size_t g_relayWaiting = 0;

} // namespace

// ---- Sources -----------------------------------------------------------------------------------------------------
// The requested country (if any) adds a country-specific list first; the other lists are always read.
std::vector<Source> DefaultSources(std::wstring_view country) {
    const std::wstring proxifly = L"https://raw.githubusercontent.com/proxifly/free-proxy-list/main/proxies/";
    std::vector<Source> sources;
    const std::wstring code = CountryOption(country);
    if (!code.empty()) sources.push_back({L"proxifly-" + code, proxifly + L"countries/" + code + L"/data.txt", code});
    sources.push_back({L"proxifly", proxifly + L"protocols/http/data.txt", {}});
    sources.push_back({L"proxifly-json", proxifly + L"all/data.json", {}});
    sources.push_back({L"TheSpeedX", L"https://raw.githubusercontent.com/TheSpeedX/PROXY-List/master/http.txt", {}});
    sources.push_back({L"monosans", L"https://raw.githubusercontent.com/monosans/proxy-list/main/proxies/http.txt", {}});
    sources.push_back({L"vakhov", L"https://raw.githubusercontent.com/vakhov/fresh-proxy-list/master/http.txt", {}});
    sources.push_back({L"hideip.me", L"https://raw.githubusercontent.com/zloi-user/hideip.me/main/http.txt", {}});
    sources.push_back({L"ProxyScrape",
                       L"https://api.proxyscrape.com/v4/free-proxy-list/get?request=display_proxies&protocol=http&proxy_format=ipport&format=text&timeout=5000",
                       {}});
    sources.push_back({L"geonode",
                       L"https://proxylist.geonode.com/api/proxy-list?limit=100&page=1&sort_by=lastChecked&sort_type=desc&protocols=http",
                       {}});
    return sources;
}

void SetSourcesForTests(std::optional<std::vector<Source>> sources) {
    {
        std::lock_guard lock(g_sourceMutex);
        g_sourceOverride = std::move(sources);
    }
    std::lock_guard lock(g_mutex);
    g_lists = {};
}

// ---- Connection budget -------------------------------------------------------------------------------------------
Permit& Permit::operator=(Permit&& other) noexcept {
    if (this != &other) {
        Release();
        held_ = other.held_;
        other.held_ = false;
    }
    return *this;
}

void Permit::Release() {
    if (!held_) return;
    held_ = false;
    {
        std::lock_guard lock(g_permitMutex);
        --g_active;
    }
    g_permitChanged.notify_all();
}

// A permit is a counted slot: the relay (a user stream in progress) waits ahead of the checks, so a refresh never
// starves playback. Waiting is a loop with a 50 ms wake-up so cancellation and the deadline are noticed.
Permit AcquirePermit(bool relay, DWORD waitMs, net::Cancellation* cancel) {
    Permit permit;
    const ULONGLONG deadline = GetTickCount64() + waitMs;
    std::unique_lock lock(g_permitMutex);
    if (relay) ++g_relayWaiting;
    for (;;) {
        if (cancel && cancel->Cancelled()) break;
        if (g_active < kMaxConnections && (relay || g_relayWaiting == 0)) {
            ++g_active;
            g_peak = std::max(g_peak, g_active);
            permit.held_ = true;
            break;
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) break;
        g_permitChanged.wait_for(lock, std::chrono::milliseconds(std::min<ULONGLONG>(deadline - now, 50)));
    }
    if (relay) --g_relayWaiting;
    lock.unlock();
    if (relay) g_permitChanged.notify_all(); // the others were waiting for the relay
    return permit;
}

size_t ActiveConnections() {
    std::lock_guard lock(g_permitMutex);
    return g_active;
}

size_t PeakConnections(bool reset) {
    std::lock_guard lock(g_permitMutex);
    const size_t peak = g_peak;
    if (reset) g_peak = g_active;
    return peak;
}

// ---- Check -------------------------------------------------------------------------------------------------------
namespace {

// Maps a failed request to Cancelled (the caller asked), Timeout (our own deadline or a WinHTTP time-out) or
// Unreachable (anything else).
TestResult::Failure Classify(HRESULT error, net::Cancellation* external, net::Cancellation& scope) {
    if (external && external->Cancelled()) return TestResult::Failure::Cancelled;
    if (scope.Cancelled() || error == HRESULT_FROM_WIN32(ERROR_WINHTTP_TIMEOUT) || error == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        return TestResult::Failure::Timeout;
    return TestResult::Failure::Unreachable;
}

HRESULT Fail(TestResult& result, TestResult::Failure failure, HRESULT error) {
    result.working = false;
    result.failure = failure;
    result.error = error;
    return error;
}

// The two checks, once the gate is passed and a permit is held.
// Check one: a plain http page whose body is known exactly. Check two (optional): an https URL that must answer a
// given status, which proves the proxy can tunnel with CONNECT and that the certificate chain stays valid. Both share
// one time budget through a scope that is cancelled after totalTimeoutMs and also follows the caller's cancellation.
HRESULT CheckProxy(std::wstring_view address, const TestOptions& options, net::Cancellation* external, TestResult& result) {
    std::optional<net::Cancellation> scope;
    if (external) scope.emplace(*external);
    else scope.emplace();
    if (options.totalTimeoutMs) scope->CancelAfter(options.totalTimeoutMs);
    auto request = [&](const std::wstring& url) {
        net::HttpRequest r;
        r.url = url;
        r.proxy = std::wstring(address);
        r.accept = L"*/*";
        r.headers = L"Cache-Control: no-cache\r\n"; // headers set: no redirect is followed, a captive portal is a failure
        r.maxBytes = 4096;
        r.timeoutMs = options.connectTimeoutMs;
        r.cancel = &*scope;
        return r;
    };

    net::HttpResult http;
    const ULONGLONG started = GetTickCount64();
    const HRESULT sent = net::HttpSend(request(options.httpUrl), http);
    result.latencyMs = static_cast<DWORD>(GetTickCount64() - started);
    result.status = http.status;
    if (FAILED(sent)) return Fail(result, Classify(sent, external, *scope), sent);
    if (http.status != 200) return Fail(result, TestResult::Failure::Status, HRESULT_FROM_WIN32(ERROR_BAD_NET_RESP));
    if (http.body != options.httpBody) return Fail(result, TestResult::Failure::Body, HRESULT_FROM_WIN32(ERROR_INVALID_DATA));
    result.working = true;

    if (options.checkHttps && !options.httpsUrl.empty()) {
        net::HttpResult secure;
        const ULONGLONG secureStarted = GetTickCount64();
        const HRESULT secureSent = net::HttpSend(request(options.httpsUrl), secure);
        result.httpsLatencyMs = static_cast<DWORD>(GetTickCount64() - secureStarted);
        if (external && external->Cancelled()) return Fail(result, TestResult::Failure::Cancelled, HRESULT_FROM_WIN32(ERROR_CANCELLED));
        result.https = SUCCEEDED(secureSent) && secure.status == options.httpsStatus;
        if (SUCCEEDED(secureSent)) result.status = secure.status;
    }
    result.error = S_OK;
    result.failure = TestResult::Failure::None;
    return S_OK;
}

} // namespace

HRESULT TestProxy(std::wstring_view address, const TestOptions& options, TestResult& result) {
    result = {};
    if (!Enabled()) return Fail(result, TestResult::Failure::Disabled, HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED));
    if (!IsValidAddress(address)) return Fail(result, TestResult::Failure::Invalid, E_INVALIDARG);
    const Permit permit = AcquirePermit(false, options.totalTimeoutMs ? options.totalTimeoutMs : 10000, options.cancel);
    if (!permit) {
        if (options.cancel && options.cancel->Cancelled()) return Fail(result, TestResult::Failure::Cancelled, HRESULT_FROM_WIN32(ERROR_CANCELLED));
        return Fail(result, TestResult::Failure::Busy, HRESULT_FROM_WIN32(ERROR_BUSY));
    }
    return CheckProxy(address, options, options.cancel, result);
}

// ---- Refresh -----------------------------------------------------------------------------------------------------
namespace {

struct Item {
    Candidate candidate;
    std::wstring source;
    bool kept = false; // a proxy of the pool, tested again
};

struct Run {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Item> queue;
    size_t planned = 0, next = 0, running = 0;
    size_t tested = 0, working = 0, https = 0, keptPassed = 0, maxWorking = 30;
    bool stop = false;
    std::vector<Proxy> found;
    std::vector<std::wstring> keptFailed;
    std::wstring source;
};

// Polled by the thread that called Refresh: deadline, progress callback and its cancellation.
class Watch {
public:
    Watch(const RefreshOptions& options, net::Cancellation& root, ULONGLONG deadline) : options_(options), root_(root), deadline_(deadline) {}
    void Poll(const RefreshProgress& progress) {
        const ULONGLONG now = GetTickCount64();
        if (!timedOut && !cancelled && now >= deadline_) {
            timedOut = true;
            root_.Cancel();
        }
        if (options_.progress && !cancelled && now - last_ >= 100) {
            last_ = now;
            bool carryOn = false;
            try {
                carryOn = options_.progress(progress);
            } catch (...) {
            }
            if (!carryOn) {
                cancelled = true;
                root_.Cancel();
            }
        }
    }
    bool timedOut = false;
    bool cancelled = false;

private:
    const RefreshOptions& options_;
    net::Cancellation& root_;
    ULONGLONG deadline_;
    ULONGLONG last_ = 0;
};

// Whatever happens (an exception, a return), the threads are stopped and joined before the objects they use go away.
struct Joiner {
    explicit Joiner(net::Cancellation& root) : root_(root) {}
    ~Joiner() {
        root_.Cancel();
        Join();
    }
    void Join() {
        for (std::thread& thread : threads)
            if (thread.joinable()) thread.join();
        threads.clear();
    }
    std::vector<std::thread> threads;

private:
    net::Cancellation& root_;
};

// The lists are read directly (system proxy settings): the free proxies only ever carry the streams and the checks.
void FetchSource(const Source& source, net::Cancellation& cancel, SourceReport& report, std::vector<Candidate>& list) {
    report.name = source.name;
    net::HttpRequest request;
    request.url = source.url;
    request.accept = L"text/plain, application/json, */*";
    request.maxBytes = kMaxListBytes;
    request.timeoutMs = 20000;
    request.cancel = &cancel;
    net::HttpResult http;
    report.error = net::HttpSend(request, http);
    report.status = http.status;
    if (FAILED(report.error)) return;
    if (http.status != 200) {
        report.error = HRESULT_FROM_WIN32(ERROR_BAD_NET_RESP);
        return;
    }
    list = ParseList(http.body);
    if (!source.country.empty())
        for (Candidate& candidate : list)
            if (candidate.country.empty()) candidate.country = source.country;
}

void TestWorker(Run& run, const TestOptions& options, net::Cancellation& root) {
    auto stopped = [&] {
        std::lock_guard lock(run.mutex);
        return run.stop || root.Cancelled();
    };
    for (;;) {
        Permit permit;
        while (!permit) {
            if (stopped()) return;
            permit = AcquirePermit(false, 100, &root);
        }
        Item item;
        {
            std::lock_guard lock(run.mutex);
            if (run.stop || run.next >= run.planned) return;
            item = run.queue[run.next++];
            run.source = item.source;
        }
        TestResult result;
        CheckProxy(item.candidate.address, options, &root, result);
        permit.Release();
        std::lock_guard lock(run.mutex);
        if (result.failure == TestResult::Failure::Cancelled) return; // not a verdict on the proxy
        ++run.tested;
        if (result.working) {
            Proxy proxy;
            proxy.address = item.candidate.address;
            proxy.country = item.candidate.country;
            proxy.https = result.https;
            proxy.latencyMs = result.latencyMs;
            proxy.checkedAt = UnixNow();
            run.found.push_back(std::move(proxy));
            ++run.working;
            if (result.https) ++run.https;
            if (item.kept) ++run.keptPassed;
            if (run.working >= run.maxWorking) run.stop = true;
        } else if (item.kept) {
            run.keptFailed.push_back(item.candidate.address);
        }
        run.changed.notify_all();
    }
}

// The proxies that passed replace their entry; a proxy of the pool that failed again counts one more failure.
void MergeResults(const Run& run, ULONGLONG now) {
    std::lock_guard lock(g_mutex);
    for (const Proxy& found : run.found) {
        const auto known = FindLocked(found.address);
        if (known == g_proxies.end()) {
            g_proxies.push_back(found);
        } else {
            const std::wstring country = known->country;
            *known = found;
            if (known->country.empty()) known->country = country;
        }
    }
    for (const std::wstring& address : run.keptFailed) {
        const auto known = FindLocked(address);
        if (known != g_proxies.end()) ++known->failures;
    }
    PruneLocked(now);
    TrimLocked();
    if (run.tested > 0) g_lastRefresh = now;
    SaveProxiesLocked();
}

} // namespace

HRESULT Refresh(const RefreshOptions& options, RefreshResult& result) {
    result = {};
    if (!Enabled()) return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
    if (g_refreshing.exchange(true)) return HRESULT_FROM_WIN32(ERROR_BUSY);
    struct Release {
        ~Release() { g_refreshing = false; }
    } release;

    const ULONGLONG started = GetTickCount64();
    const DWORD maxMs = options.maxMs == 0 ? kMaxRefreshMs : std::min<DWORD>(options.maxMs, kMaxRefreshMs);
    const std::wstring country = CountryOption(options.country);
    net::Cancellation root;
    Joiner joiner(root);
    Watch watch(options, root, started + maxMs);

    // 1. The candidates: the lists read less than 5 minutes ago are not read again.
    std::vector<Item> fresh;
    {
        std::lock_guard lock(g_mutex);
        EnsureLoadedLocked();
        const ULONGLONG now = UnixNow();
        if (!options.force && !g_lists.candidates.empty() && g_lists.fetched <= now && now - g_lists.fetched < kListCacheSeconds &&
            (country.empty() || g_lists.country == country)) {
            result.listsFromCache = true;
            for (const Candidate& candidate : g_lists.candidates) fresh.push_back({candidate, L"cache", false});
            result.sources = g_lists.reports;
            for (SourceReport& report : result.sources) report.cached = true;
            if (result.sources.empty()) result.sources.push_back({L"saved lists", fresh.size(), S_OK, 200, true});
        }
    }
    if (!result.listsFromCache) {
        const std::vector<Source> sources = ActiveSources(country);
        std::vector<SourceReport> reports(sources.size());
        std::vector<std::vector<Candidate>> lists(sources.size());
        std::mutex mutex;
        std::condition_variable changed;
        size_t finished = 0;
        std::wstring last = sources.empty() ? std::wstring() : sources.front().name;
        std::atomic<size_t> next{0};
        for (size_t w = 0; w < std::min<size_t>(sources.size(), 6); ++w)
            joiner.threads.emplace_back([&] {
                for (size_t i = next++; i < sources.size(); i = next++) {
                    FetchSource(sources[i], root, reports[i], lists[i]);
                    {
                        std::lock_guard lock(mutex);
                        ++finished;
                        last = sources[i].name;
                    }
                    changed.notify_all();
                }
            });
        for (;;) {
            RefreshProgress progress;
            bool done = false;
            {
                std::unique_lock lock(mutex);
                changed.wait_for(lock, std::chrono::milliseconds(50), [&] { return finished == sources.size(); });
                done = finished == sources.size();
                progress.source = last;
            }
            if (done) break;
            watch.Poll(progress);
        }
        joiner.Join();
        if (watch.cancelled) {
            result.cancelled = true;
            result.milliseconds = GetTickCount64() - started;
            return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        }

        std::unordered_map<uint64_t, size_t, KeyHash> seen;
        bool answered = false;
        for (size_t s = 0; s < sources.size(); ++s) {
            answered = answered || (SUCCEEDED(reports[s].error) && reports[s].status == 200);
            for (Candidate& candidate : lists[s]) {
                if (candidate.protocol != Protocol::Http && candidate.protocol != Protocol::Https) {
                    ++reports[s].nonHttp;
                    continue;
                }
                ++reports[s].candidates;
                uint32_t ip = 0;
                unsigned port = 0;
                if (fresh.size() >= kMaxCandidates || !ParseAddress(candidate.address, ip, port)) continue;
                const auto [slot, inserted] = seen.try_emplace(KeyOf(ip, port), fresh.size());
                if (inserted) fresh.push_back({std::move(candidate), sources[s].name, false});
                else if (fresh[slot->second].candidate.country.empty()) fresh[slot->second].candidate.country = candidate.country;
            }
        }
        result.sources = reports;
        if (answered) {
            std::lock_guard lock(g_mutex);
            g_lists = {};
            for (const Item& item : fresh) g_lists.candidates.push_back(item.candidate);
            g_lists.fetched = UnixNow();
            g_lists.country = country;
            g_lists.reports = reports;
            SaveListsLocked();
        }
    }

    // 2. The queue: the proxies kept from the last run first (they are tested again), then the new candidates in random
    // order, those of the preferred country before the others.
    std::vector<Item> queue;
    std::unordered_set<std::wstring> kept;
    for (Proxy& proxy : Working(country)) {
        kept.insert(proxy.address);
        queue.push_back({Candidate{proxy.address, proxy.country, Protocol::Http}, L"saved", true});
    }
    std::erase_if(fresh, [&kept](const Item& item) { return kept.count(item.candidate.address) != 0; });
    uint64_t seed = 0;
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&seed), sizeof(seed), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
        seed = GetTickCount64();
    std::mt19937_64 random(seed);
    std::shuffle(fresh.begin(), fresh.end(), random);
    if (!country.empty())
        std::stable_partition(fresh.begin(), fresh.end(), [&country](const Item& item) { return SameCountry(item.candidate.country, country); });
    for (Item& item : fresh) queue.push_back(std::move(item));
    fresh.clear();
    result.candidates = queue.size();
    if (queue.empty()) {
        result.milliseconds = GetTickCount64() - started;
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }

    // 3. The tests.
    Run run;
    run.queue = std::move(queue);
    run.planned = std::min(run.queue.size(), options.maxTests);
    run.maxWorking = std::max<size_t>(options.maxWorking, 1);
    TestOptions test = options.test;
    test.cancel = &root;
    const size_t threads = std::min(std::clamp<size_t>(options.concurrency, 1, kMaxConnections), std::max<size_t>(run.planned, 1));
    if (run.planned > 0) {
        run.running = threads;
        for (size_t t = 0; t < threads; ++t)
            joiner.threads.emplace_back([&] {
                TestWorker(run, test, root);
                {
                    std::lock_guard lock(run.mutex);
                    --run.running;
                }
                run.changed.notify_all();
            });
    }
    for (;;) {
        RefreshProgress progress;
        bool done = false, stopping = false;
        {
            std::unique_lock lock(run.mutex);
            run.changed.wait_for(lock, std::chrono::milliseconds(50), [&] { return run.running == 0; });
            done = run.running == 0;
            stopping = run.stop;
            progress = {run.planned, run.tested, run.working, run.source};
        }
        if (done) break;
        if (stopping) root.Cancel(); // enough proxies: the tests still running are of no use
        watch.Poll(progress);
        if (watch.cancelled || watch.timedOut) {
            std::lock_guard lock(run.mutex);
            run.stop = true;
        }
    }
    joiner.Join();

    result.tested = run.tested;
    result.working = run.working;
    result.https = run.https;
    result.kept = run.keptPassed;
    result.cancelled = watch.cancelled;
    result.timedOut = watch.timedOut;
    MergeResults(run, UnixNow());
    result.milliseconds = GetTickCount64() - started;
    return result.cancelled ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : S_OK;
}

// ---- Use ---------------------------------------------------------------------------------------------------------
std::vector<Proxy> Working(std::wstring_view country) {
    std::vector<Proxy> list;
    {
        std::lock_guard lock(g_mutex);
        EnsureLoadedLocked();
        PruneLocked(UnixNow());
        list = g_proxies;
    }
    Rank(list, country);
    return list;
}

std::optional<Proxy> Pick(std::wstring_view country, const std::vector<std::wstring>& excluded) {
    if (!Enabled()) return std::nullopt;
    for (Proxy& proxy : Working(country))
        if (std::find(excluded.begin(), excluded.end(), proxy.address) == excluded.end()) return std::move(proxy);
    return std::nullopt;
}

void Report(std::wstring_view address, bool ok) {
    std::lock_guard lock(g_mutex);
    EnsureLoadedLocked();
    const auto known = FindLocked(address);
    if (known == g_proxies.end()) return;
    if (ok) {
        if (known->failures == 0) return;
        known->failures = 0;
    } else if (++known->failures >= kMaxFailures) {
        g_proxies.erase(known);
    }
    SaveProxiesLocked();
}

size_t Count() {
    std::lock_guard lock(g_mutex);
    EnsureLoadedLocked();
    PruneLocked(UnixNow());
    return g_proxies.size();
}

ULONGLONG LastRefresh() {
    std::lock_guard lock(g_mutex);
    EnsureLoadedLocked();
    return g_lastRefresh;
}

void Clear() {
    std::lock_guard lock(g_mutex);
    EnsureLoadedLocked();
    g_proxies.clear();
    g_lastRefresh = 0;
    g_lists = {};
    const std::filesystem::path directory = DirectoryLocked();
    if (directory.empty()) return;
    for (const wchar_t* name : {L"proxies.txt", L"candidates.txt"}) DeleteFileW((directory / name).c_str());
}

void SetStorageDirectory(std::filesystem::path directory) {
    std::lock_guard lock(g_mutex);
    g_directory = std::move(directory);
    LoadLocked();
}

std::filesystem::path StorageDirectory() {
    std::lock_guard lock(g_mutex);
    return DirectoryLocked();
}

void AddForTests(const std::vector<Proxy>& proxies) {
    std::lock_guard lock(g_mutex);
    EnsureLoadedLocked();
    for (const Proxy& proxy : proxies) {
        Proxy entry = proxy;
        if (entry.checkedAt == 0) entry.checkedAt = UnixNow();
        const auto known = FindLocked(entry.address);
        if (known == g_proxies.end()) g_proxies.push_back(std::move(entry));
        else *known = std::move(entry);
    }
    TrimLocked();
    SaveProxiesLocked();
}

} // namespace maximus_studio::proxy
