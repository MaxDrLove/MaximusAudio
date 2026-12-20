// HTTP, JSON and URL helpers shared by every online feature of the studio: the online catalogs, the Player (stream
// probes, radio metadata, downloads), UPnP and casting requests, and the free-proxy checks. Built on WinHTTP.
// Requests are synchronous and block, so they must run on a worker thread, never on the UI thread; a Cancellation lets
// another thread (or a timer) abort them. The file holds a small strict JSON parser, the rules that decide whether a URL
// may be fetched through a free proxy, the Cancellation class, and the request code (HttpSend reads a whole body,
// HttpStream hands out the body piece by piece).
#include "Network.h"
#include "IcyMetadata.h"
#include "MaximusVersion.h"
#include "MediaLinks.h"

#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>

namespace maximus_studio::net {
namespace {

// The version is a narrow string literal; the two-step macro expands it first and then pastes the wide prefix on it.
#define MAXIMUS_WIDEN2(text) L##text
#define MAXIMUS_WIDEN(text) MAXIMUS_WIDEN2(text)
constexpr wchar_t kUserAgent[] = L"MaximusAudio/" MAXIMUS_WIDEN(MAXIMUS_PRODUCT_VERSION_TEXT) L" (Windows audio studio)";
// Default WinHTTP timeouts in milliseconds; waiting for the answer is allowed to take longer than the other steps.
constexpr int kResolveMs = 5000, kConnectMs = 5000, kSendMs = 5000, kReceiveMs = 8000;

// Owner of one WinHTTP handle (session, connection or request): closed once, by Close or the destructor.
struct Handle {
    HINTERNET h = nullptr;
    explicit Handle(HINTERNET value) : h(value) {}
    ~Handle() { Close(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const { return h != nullptr; }
    void Close() {
        if (h) WinHttpCloseHandle(h);
        h = nullptr;
    }
};

HRESULT LastError() { return HRESULT_FROM_WIN32(GetLastError()); }

// A radio stream answers with its metadata interval; the first block after that many bytes of audio names the song.
HRESULT ReadIcyStream(HINTERNET request, std::string& block) {
    wchar_t value[24]{};
    DWORD size = sizeof(value);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, L"icy-metaint", value, &size, WINHTTP_NO_HEADER_INDEX))
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    // icy-metaint: number of audio bytes between two metadata blocks; a larger value is refused to bound the memory used.
    const unsigned long metaint = wcstoul(value, nullptr, 10);
    if (metaint == 0 || metaint > 65536) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    std::string stream;
    char chunk[4096];
    for (;;) {
        DWORD read = 0;
        if (!WinHttpReadData(request, chunk, sizeof(chunk), &read)) return LastError();
        if (!read) return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
        stream.append(chunk, read);
        if (ReadIcyBlock(stream, metaint, block) == IcyRead::Complete) return S_OK;
    }
}

// Test hook installed by SetTransport: when set, it answers requests instead of the network.
std::atomic<Transport> g_transport{nullptr};

// Recursive-descent JSON parser over UTF-8 text. Strings are decoded into UTF-8 first and converted to UTF-16 once
// complete. In tolerant mode (answers of web services) lone surrogates, raw control characters and unknown escapes
// are accepted instead of rejecting the document.
class Parser {
public:
    Parser(std::string_view text, bool tolerant) : text_(text), tolerant_(tolerant) {}

    bool Document(JsonValue& out) {
        // Skip a UTF-8 byte order mark, which some servers put before the document.
        if (text_.size() >= 3 && text_.substr(0, 3) == "\xEF\xBB\xBF") pos_ = 3;
        if (!Value(out, 0)) return false;
        Space();
        return pos_ == text_.size();
    }

private:
    // Nesting limit that keeps a hostile document from exhausting the stack.
    static constexpr int kMaxDepth = 64;
    std::string_view text_;
    bool tolerant_;
    size_t pos_ = 0;

    void Space() {
        while (pos_ < text_.size() && (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\n' || text_[pos_] == '\r')) ++pos_;
    }
    bool Take(char c) {
        Space();
        if (pos_ >= text_.size() || text_[pos_] != c) return false;
        ++pos_;
        return true;
    }
    bool Word(std::string_view word) {
        if (text_.substr(pos_, word.size()) != word) return false;
        pos_ += word.size();
        return true;
    }
    // The four hex digits of a unicode escape sequence.
    bool Hex4(unsigned& code) {
        if (pos_ + 4 > text_.size()) return false;
        code = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text_[pos_++];
            code <<= 4;
            if (c >= '0' && c <= '9') code |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') code |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') code |= static_cast<unsigned>(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    // Reads a quoted string, resolving the escape sequences. A code point written as a surrogate pair of two unicode
    // escapes is joined back into one code point before it is stored as UTF-8.
    bool String(std::wstring& out) {
        if (!Take('"')) return false;
        std::string raw;
        while (pos_ < text_.size()) {
            const char c = text_[pos_++];
            if (c == '"') {
                out = Utf8ToWide(raw);
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20 && !tolerant_) return false;
            if (c != '\\') {
                raw += c;
                continue;
            }
            if (pos_ >= text_.size()) return false;
            const char e = text_[pos_++];
            switch (e) {
            case '"': raw += '"'; break;
            case '\\': raw += '\\'; break;
            case '/': raw += '/'; break;
            case 'b': raw += '\b'; break;
            case 'f': raw += '\f'; break;
            case 'n': raw += '\n'; break;
            case 'r': raw += '\r'; break;
            case 't': raw += '\t'; break;
            case 'u': {
                unsigned code = 0;
                if (!Hex4(code)) return false;
                // A high surrogate (D800-DBFF) must be followed by a low one (DC00-DFFF); together they encode
                // a code point above FFFF as 0x10000 plus 10 bits from each half.
                if (code >= 0xD800 && code <= 0xDBFF) {
                    const size_t after = pos_;
                    unsigned low = 0;
                    if (Word("\\u") && Hex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    } else if (tolerant_) { // title cut in the middle of an emoji
                        pos_ = after;
                        code = 0xFFFD;
                    } else return false;
                } else if (code >= 0xDC00 && code <= 0xDFFF) {
                    if (!tolerant_) return false;
                    code = 0xFFFD;
                }
                // Append the code point as UTF-8: 1 byte below 0x80, 2 below 0x800, 3 below 0x10000, else 4.
                if (code < 0x80) raw += static_cast<char>(code);
                else if (code < 0x800) {
                    raw += static_cast<char>(0xC0 | (code >> 6));
                    raw += static_cast<char>(0x80 | (code & 0x3F));
                } else if (code < 0x10000) {
                    raw += static_cast<char>(0xE0 | (code >> 12));
                    raw += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                    raw += static_cast<char>(0x80 | (code & 0x3F));
                } else {
                    raw += static_cast<char>(0xF0 | (code >> 18));
                    raw += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                    raw += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                    raw += static_cast<char>(0x80 | (code & 0x3F));
                }
                break;
            }
            default:
                if (!tolerant_) return false;
                raw += e;
                break;
            }
        }
        return false;
    }
    // JSON number grammar: optional minus, integer digits, optional fraction and optional exponent. NaN and infinity
    // (a value too large for a double) are refused.
    bool Number(double& out) {
        const size_t start = pos_;
        if (pos_ < text_.size() && text_[pos_] == '-') ++pos_;
        const auto digits = [&] {
            const size_t from = pos_;
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
            return pos_ > from;
        };
        if (!digits()) return false;
        if (pos_ < text_.size() && text_[pos_] == '.') {
            ++pos_;
            if (!digits()) return false;
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) ++pos_;
            if (!digits()) return false;
        }
        const char* first = text_.data() + start;
        const char* last = text_.data() + pos_;
        const auto [end, error] = std::from_chars(first, last, out); // independent of the Windows locale
        return error == std::errc() && end == last && std::isfinite(out);
    }
    // One value of any kind, chosen by its first character; depth counts the enclosing arrays and objects.
    bool Value(JsonValue& out, int depth) {
        if (depth > kMaxDepth) return false;
        Space();
        if (pos_ >= text_.size()) return false;
        switch (text_[pos_]) {
        case '{': {
            ++pos_;
            out.kind = JsonValue::Kind::Object;
            if (Take('}')) return true;
            do {
                std::wstring key;
                JsonValue value;
                if (!String(key) || !Take(':') || !Value(value, depth + 1)) return false;
                out.members.emplace_back(std::move(key), std::move(value));
            } while (Take(','));
            return Take('}');
        }
        case '[': {
            ++pos_;
            out.kind = JsonValue::Kind::Array;
            if (Take(']')) return true;
            do {
                JsonValue value;
                if (!Value(value, depth + 1)) return false;
                out.items.push_back(std::move(value));
            } while (Take(','));
            return Take(']');
        }
        case '"':
            out.kind = JsonValue::Kind::String;
            return String(out.text);
        case 't':
            out.kind = JsonValue::Kind::Bool;
            out.boolean = true;
            return Word("true");
        case 'f':
            out.kind = JsonValue::Kind::Bool;
            return Word("false");
        case 'n':
            return Word("null");
        default:
            out.kind = JsonValue::Kind::Number;
            return Number(out.number);
        }
    }
};
} // namespace

// Both conversions ask Windows for the size first, then convert into a buffer of exactly that size. Invalid input is
// converted leniently (replacement characters); a failed conversion yields an empty string.
std::wstring Utf8ToWide(std::string_view text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(std::max(size, 0)), L'\0');
    if (size > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(std::max(size, 0)), '\0');
    if (size > 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

// Percent-encodes the UTF-8 bytes of the text, leaving only the unreserved characters of RFC 3986 (letters, digits and
// - _ . ~) as they are.
std::wstring UrlEncode(std::wstring_view text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::wstring out;
    for (const unsigned char c : WideToUtf8(text)) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<wchar_t>(c);
        } else {
            out += L'%';
            out += static_cast<wchar_t>(kHex[c >> 4]);
            out += static_cast<wchar_t>(kHex[c & 15]);
        }
    }
    return out;
}

// Member lookup in an object (first member with that name). The typed getters below return the fallback when the member
// is missing or has another kind, so callers can read loosely typed service answers without checking each step.
const JsonValue* JsonValue::Find(std::wstring_view key) const {
    if (kind != Kind::Object) return nullptr;
    const auto found = std::find_if(members.begin(), members.end(), [key](const auto& m) { return m.first == key; });
    return found == members.end() ? nullptr : &found->second;
}

std::wstring JsonValue::String(std::wstring_view key) const {
    const JsonValue* value = Find(key);
    return value && value->kind == Kind::String ? value->text : std::wstring();
}

double JsonValue::Number(std::wstring_view key, double fallback) const {
    const JsonValue* value = Find(key);
    return value && value->kind == Kind::Number ? value->number : fallback;
}

bool JsonValue::Bool(std::wstring_view key, bool fallback) const {
    const JsonValue* value = Find(key);
    return value && value->kind == Kind::Bool ? value->boolean : fallback;
}

bool ParseJson(std::string_view utf8, JsonValue& out, bool tolerant) {
    out = JsonValue{};
    return Parser(utf8, tolerant).Document(out);
}

void SetTransport(Transport transport) { g_transport = transport; }

// Convenience GET with the default options of HttpRequest.

HRESULT HttpGet(std::wstring_view url, HttpResult& result, size_t maxBytes) {
    HttpRequest request;
    request.url = url;
    request.maxBytes = maxBytes;
    return HttpSend(request, result);
}

// Builds an application/x-www-form-urlencoded body: name=value pairs joined by ampersands, both sides percent-encoded.
std::string FormBody(const std::vector<std::pair<std::wstring, std::wstring>>& fields) {
    std::string body;
    for (const auto& [key, value] : fields) {
        if (!body.empty()) body += '&';
        body += WideToUtf8(UrlEncode(key)) + '=' + WideToUtf8(UrlEncode(value));
    }
    return body;
}

namespace {

// ---- Free-proxy rules --------------------------------------------------------------------------------------------
// Set only by tests: loopback addresses then count as public so that fake proxies and servers on 127.0.0.1 can be used.
std::atomic<bool> g_allowPrivateTargets{false};

bool IsDigit(wchar_t c) { return c >= L'0' && c <= L'9'; }

int HexValue(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return c - L'a' + 10;
    if (c >= L'A' && c <= L'F') return c - L'A' + 10;
    return -1;
}

// Locale-independent lower-casing of ASCII letters only (host names and header names are ASCII).
std::wstring AsciiLowerCopy(std::wstring_view text) {
    std::wstring out(text);
    for (auto& c : out)
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    return out;
}

// A part of a dotted IPv4 address as the C library reads it: decimal digits, or 0x followed by hex digits.
bool NumberToken(std::wstring_view token) {
    if (token.empty()) return false;
    if (token.size() >= 2 && token[0] == L'0' && (token[1] == L'x' || token[1] == L'X'))
        return std::all_of(token.begin() + 2, token.end(), [](wchar_t c) { return HexValue(c) >= 0; });
    return std::all_of(token.begin(), token.end(), IsDigit);
}

// Value of such a part using the classic base rules: 0x is hexadecimal, a leading 0 is octal, anything else decimal.
// Fails on an invalid digit or a value above 32 bits.
bool ParseNumber(std::wstring_view token, uint64_t& value) {
    unsigned radix = 10;
    if (token.size() >= 2 && token[0] == L'0' && (token[1] == L'x' || token[1] == L'X')) {
        radix = 16;
        token.remove_prefix(2);
    } else if (token.size() >= 2 && token[0] == L'0') {
        radix = 8;
        token.remove_prefix(1);
    }
    value = 0;
    for (const wchar_t c : token) {
        const int digit = HexValue(c);
        if (digit < 0 || static_cast<unsigned>(digit) >= radix) return false;
        value = value * radix + static_cast<unsigned>(digit);
        if (value > 0xFFFFFFFFull) return false;
    }
    return true;
}

enum class HostKind { Name, Address, Invalid };

// An HTTP client reads "127.1", "0x7f.1", "0177.0.0.1" and "2130706433" as 127.0.0.1: a host whose last label is a
// number is an IPv4 address in one of those notations, or nothing valid.
HostKind ParseHostNumber(std::wstring_view host, uint32_t& value) {
    if (host.size() > 1 && host.back() == L'.') host.remove_suffix(1);
    const size_t lastDot = host.rfind(L'.');
    if (!NumberToken(lastDot == std::wstring_view::npos ? host : host.substr(lastDot + 1))) return HostKind::Name;
    uint64_t numbers[4]{};
    size_t count = 0;
    for (size_t pos = 0;;) {
        const size_t dot = host.find(L'.', pos);
        const auto part = host.substr(pos, dot == std::wstring_view::npos ? std::wstring_view::npos : dot - pos);
        if (count == std::size(numbers) || !NumberToken(part) || !ParseNumber(part, numbers[count])) return HostKind::Invalid;
        ++count;
        if (dot == std::wstring_view::npos) break;
        pos = dot + 1;
    }
    for (size_t i = 0; i + 1 < count; ++i)
        if (numbers[i] > 255) return HostKind::Invalid;
    // The last number fills all the remaining bytes (32 bits when alone, 24 after one dot, 16 after two, 8 after
    // three), so it must fit in them; the earlier numbers are single bytes.
    if (numbers[count - 1] >= (uint64_t{1} << (8 * (5 - count)))) return HostKind::Invalid;
    value = static_cast<uint32_t>(numbers[count - 1]);
    for (size_t i = 0; i + 1 < count; ++i) value |= static_cast<uint32_t>(numbers[i] << (24 - 8 * i));
    return HostKind::Address;
}

// Global unicast 2000::/3 without the documentation, Teredo and 6to4 prefixes; every other form is refused.
bool PublicIPv6(std::wstring_view text) {
    if (text.size() < 3 || text.size() > 45 || text.find(L":::") != std::wstring_view::npos) return false;
    for (const wchar_t c : text)
        if (c != L':' && HexValue(c) < 0) return false;
    const size_t colon = text.find(L':');
    if (colon == 0 || colon > 4) return false;
    const auto group = [](std::wstring_view digits) {
        unsigned value = 0;
        for (const wchar_t c : digits) value = value * 16 + static_cast<unsigned>(HexValue(c));
        return value;
    };
    const unsigned first = group(text.substr(0, colon));
    if (first < 0x2000 || first > 0x3FFF || first == 0x2002) return false;
    const auto rest = text.substr(colon + 1);
    unsigned second = 0;
    if (!rest.starts_with(L':')) {
        const size_t next = rest.find(L':');
        const auto digits = rest.substr(0, next);
        if (digits.empty() || digits.size() > 4) return false;
        second = group(digits);
    }
    // 2001:0::/32 is Teredo and 2001:db8::/32 is the documentation range; 2002::/16 (6to4) was refused above.
    return !(first == 0x2001 && (second == 0 || second == 0x0DB8));
}

// A DNS name that can only be public: dotted (a single label is a local name), valid labels of at most 63 characters,
// at most 253 characters in total, and none of the suffixes reserved for local networks.
bool PublicName(std::wstring_view host) {
    if (host.size() > 1 && host.back() == L'.') host.remove_suffix(1);
    if (host.empty() || host.size() > 253) return false;
    const std::wstring name = AsciiLowerCopy(host);
    if (g_allowPrivateTargets && (name == L"localhost" || name.ends_with(L".localhost"))) return true;
    if (name.find(L'.') == std::wstring::npos) return false; // a single label is a local name
    for (size_t pos = 0; pos < name.size();) {
        const size_t dot = name.find(L'.', pos);
        const std::wstring_view label = std::wstring_view(name).substr(pos, dot == std::wstring::npos ? std::wstring::npos : dot - pos);
        if (label.empty() || label.size() > 63 || label.front() == L'-' || label.back() == L'-') return false;
        for (const wchar_t c : label)
            if (!((c >= L'a' && c <= L'z') || IsDigit(c) || c == L'-' || c == L'_')) return false;
        if (dot == std::wstring::npos) break;
        pos = dot + 1;
    }
    for (const std::wstring_view suffix : {L".localhost", L".local", L".localdomain", L".internal", L".lan", L".home", L".home.arpa",
                                           L".corp", L".intranet", L".private", L".in-addr.arpa", L".ip6.arpa"})
        if (name.ends_with(suffix)) return false;
    return true;
}

// Pieces of an absolute http(s) URL. Only the strict reading of ParseTarget is trusted: the proxy rules are checked on
// these pieces, and the same pieces are used to connect.
struct Target {
    bool https = false;
    std::wstring host; // as written, "[v6]" with its brackets
    unsigned port = 0;
    size_t pathStart = 0; // offset of the path in the URL, url.size() if none
};

// The authority of an absolute http(s) URL read the strict way: false for anything ambiguous or malformed.
bool ParseTarget(std::wstring_view url, Target& target) {
    target = Target{};
    if (url.size() > 8192) return false;
    // Spaces, control and non-ASCII characters are refused, so the URL cannot be read differently by these rules and
    // by WinHTTP; an over-long URL is refused too.
    for (const wchar_t c : url)
        if (c <= L' ' || c >= 0x7F) return false;
    size_t start = 0;
    if (url.size() > 8 && AsciiLowerCopy(url.substr(0, 8)) == L"https://") {
        target.https = true;
        start = 8;
    } else if (url.size() > 7 && AsciiLowerCopy(url.substr(0, 7)) == L"http://") {
        start = 7;
    } else {
        return false;
    }
    // The authority ends at the first slash, question mark or number sign. User information (an at sign) and a
    // backslash are refused because clients disagree on how to read them.
    const size_t end = std::min(url.find_first_of(L"/?#", start), url.size());
    const auto authority = url.substr(start, end - start);
    if (authority.empty() || authority.find_first_of(L"@\\") != std::wstring_view::npos) return false;
    std::wstring_view host = authority, port;
    if (authority.front() == L'[') {
        const size_t close = authority.find(L']');
        if (close == std::wstring_view::npos) return false;
        host = authority.substr(0, close + 1);
        port = authority.substr(close + 1);
        if (!port.empty() && port.front() != L':') return false;
    } else if (const size_t colon = authority.find(L':'); colon != std::wstring_view::npos) {
        host = authority.substr(0, colon);
        port = authority.substr(colon);
    }
    target.port = target.https ? 443 : 80;
    if (!port.empty()) {
        port.remove_prefix(1);
        if (port.empty() || port.size() > 5 || !std::all_of(port.begin(), port.end(), IsDigit)) return false;
        target.port = 0;
        for (const wchar_t c : port) target.port = target.port * 10 + static_cast<unsigned>(c - L'0');
        if (target.port == 0 || target.port > 65535) return false;
    }
    target.host.assign(host);
    target.pathStart = end;
    return true;
}

// Same host with or without IPv6 brackets, ignoring ASCII case.
bool SameHost(std::wstring_view a, std::wstring_view b) {
    const auto bare = [](std::wstring_view host) {
        if (host.size() >= 2 && host.front() == L'[' && host.back() == L']') host = host.substr(1, host.size() - 2);
        return AsciiLowerCopy(host);
    };
    return bare(a) == bare(b);
}

// "host:port" of an HTTP proxy: one plain name or IPv4 address, nothing else (no scheme, list, user information).
bool IsProxyAddress(std::wstring_view address) {
    const size_t colon = address.rfind(L':');
    if (colon == std::wstring_view::npos || colon == 0 || colon + 1 >= address.size() || address.size() > 260) return false;
    const auto host = address.substr(0, colon), port = address.substr(colon + 1);
    if (port.size() > 5 || !std::all_of(port.begin(), port.end(), IsDigit)) return false;
    const unsigned number = static_cast<unsigned>(std::stoul(std::wstring(port)));
    if (number == 0 || number > 65535 || host.front() == L'-' || host.front() == L'.' || host.back() == L'.') return false;
    return std::all_of(host.begin(), host.end(), [](wchar_t c) {
        return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || IsDigit(c) || c == L'-' || c == L'.';
    });
}

// Header lines of a proxied request: "Name: value", and no name that smells of a credential.
HRESULT CheckProxyHeaders(std::wstring_view block) {
    // Substrings of a header name that suggest a secret; such a header is never sent through a public proxy.
    static constexpr std::wstring_view kCredentialWords[] = {L"auth", L"cookie", L"token", L"secret", L"password", L"passwd", L"credential",
                                                             L"key", L"bearer", L"session", L"signature", L"jwt", L"x-amz-", L"x-goog-"};
    for (size_t pos = 0; pos < block.size();) {
        const size_t end = block.find_first_of(L"\r\n", pos);
        const auto line = block.substr(pos, end == std::wstring_view::npos ? std::wstring_view::npos : end - pos);
        pos = end == std::wstring_view::npos ? block.size() : end + 1;
        if (line.empty()) continue;
        const size_t colon = line.find(L':');
        if (colon == std::wstring_view::npos || colon == 0) return E_INVALIDARG;
        std::wstring name = AsciiLowerCopy(line.substr(0, colon));
        while (!name.empty() && (name.back() == L' ' || name.back() == L'\t')) name.pop_back();
        if (name.empty() || !std::all_of(name.begin(), name.end(), [](wchar_t c) {
                return (c >= L'a' && c <= L'z') || IsDigit(c) || c == L'-' || c == L'_' || c == L'.';
            })) return E_INVALIDARG;
        for (const auto word : kCredentialWords)
            if (name.find(word) != std::wstring::npos) return E_INVALIDARG;
        for (const wchar_t c : line.substr(colon + 1))
            if ((c < L' ' && c != L'\t') || c == 0x7F) return E_INVALIDARG;
    }
    return S_OK;
}

// Gate of every proxied request: plain GET or HEAD without a body, a well-formed proxy address, a public target and
// headers without credentials. Anything else is refused with E_INVALIDARG before a connection is made.
HRESULT CheckProxyRequest(const HttpRequest& spec) {
    if (spec.direct || !spec.body.empty() || (spec.method != L"GET" && spec.method != L"HEAD") || !IsProxyAddress(spec.proxy) ||
        FAILED(CheckProxyTarget(spec.url))) return E_INVALIDARG;
    return CheckProxyHeaders(L"Accept: " + spec.accept + L"\r\n" + spec.headers);
}

// Text of a response header or header block. WinHttpQueryHeaders is called twice: the first call fails with
// ERROR_INSUFFICIENT_BUFFER and reports the size in bytes; blocks above 256 KB are ignored as hostile.
std::wstring QueryText(HINTERNET request, DWORD level) {
    DWORD size = 0;
    WinHttpQueryHeaders(request, level, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size < sizeof(wchar_t) || size > (256u << 10)) return {};
    std::wstring text(size / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(request, level, WINHTTP_HEADER_NAME_BY_INDEX, text.data(), &size, WINHTTP_NO_HEADER_INDEX)) return {};
    text.resize(size / sizeof(wchar_t));
    while (!text.empty() && text.back() == L'\0') text.pop_back();
    return text;
}

// Statuses that name a new location in the Location header.
bool IsRedirect(DWORD status) { return status == 301 || status == 302 || status == 303 || status == 307 || status == 308; }

// Ends the use of a request by its owner: when Cancel() closed the handle already, nobody may close it again.
struct CancelScope {
    Cancellation* cancel;
    Handle& request;
    ~CancelScope() {
        if (cancel && request.h && !cancel->Detach(request.h)) request.h = nullptr;
    }
};

// Only modern TLS is allowed. TLS 1.3 needs a recent Windows 10 or 11, so a refusal falls back to TLS 1.2 alone.
void SetTls(HINTERNET session) {
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2; // Windows 10 without TLS 1.3
        WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    }
}

// 0 selects the default timeouts above; otherwise one value applies to resolve, connect, send and receive, capped at
// ten minutes (600000 ms).
void SetTimeouts(HINTERNET session, DWORD timeoutMs) {
    if (!timeoutMs) {
        WinHttpSetTimeouts(session, kResolveMs, kConnectMs, kSendMs, kReceiveMs);
        return;
    }
    const int ms = static_cast<int>(std::min<DWORD>(timeoutMs, 600000));
    WinHttpSetTimeouts(session, ms, ms, ms, ms);
}

} // namespace

// Reserved IPv4 blocks: base address (host byte order) and prefix length. An address is not public when masking it to
// the prefix gives the base: loopback, private, shared, link-local, test and documentation nets, multicast, reserved.
bool IsPublicIPv4(uint32_t address) {
    struct Range { uint32_t base; int bits; };
    static constexpr Range kReserved[] = {{0x00000000, 8},  {0x0A000000, 8},  {0x64400000, 10}, {0x7F000000, 8},  {0xA9FE0000, 16},
                                          {0xAC100000, 12}, {0xC0000000, 24}, {0xC0000200, 24}, {0xC0A80000, 16}, {0xC6120000, 15},
                                          {0xC6336400, 24}, {0xCB007100, 24}, {0xE0000000, 4},  {0xF0000000, 4}};
    if (g_allowPrivateTargets && (address >> 24) == 127) return true;
    for (const auto& range : kReserved)
        if ((address & (~uint32_t{0} << (32 - range.bits))) == range.base) return false;
    return true;
}

// Public means safe to reach through an untrusted proxy: a bracketed IPv6 address, an IPv4 address in any notation, or
// a DNS name. Over-long or malformed hosts are refused.
bool IsPublicHost(std::wstring_view host) {
    if (host.empty() || host.size() > 255) return false;
    if (host.front() == L'[') return host.back() == L']' && PublicIPv6(host.substr(1, host.size() - 2));
    uint32_t address = 0;
    switch (ParseHostNumber(host, address)) {
    case HostKind::Address: return IsPublicIPv4(address);
    case HostKind::Invalid: return false;
    case HostKind::Name: break;
    }
    return PublicName(host);
}

// Inclusive port ranges of well-known non-HTTP services (mail, remote access, file sharing, databases, message brokers,
// IRC...). A proxy must never be used to reach them, or it could be abused to attack those services. Port 0 and
// ports above 65535 are treated as blocked.
bool IsServicePort(unsigned port) {
    struct Range { unsigned first, last; };
    static constexpr Range kBlocked[] = {{20, 23},     {25, 25},     {53, 53},     {69, 69},     {79, 79},     {110, 111},   {119, 119},
                                         {123, 123},   {135, 139},   {143, 143},   {161, 162},   {179, 179},   {389, 389},   {427, 427},
                                         {445, 445},   {465, 465},   {500, 500},   {512, 515},   {548, 548},   {554, 554},   {587, 587},
                                         {631, 631},   {636, 636},   {873, 873},   {993, 993},   {995, 995},   {1433, 1434}, {1521, 1521},
                                         {1723, 1723}, {2049, 2049}, {2181, 2181}, {2375, 2376}, {2379, 2380}, {3306, 3306}, {3389, 3389},
                                         {4369, 4369}, {5060, 5061}, {5432, 5432}, {5555, 5555}, {5672, 5672}, {5900, 5902}, {6000, 6000},
                                         {6379, 6379}, {6667, 6667}, {6697, 6697}, {8009, 8009}, {9042, 9042}, {9092, 9092}, {11211, 11211},
                                         {27017, 27019}};
    if (port == 0 || port > 65535) return true;
    return std::any_of(std::begin(kBlocked), std::end(kBlocked), [port](const Range& r) { return port >= r.first && port <= r.last; });
}

// The checks every proxied URL (also each redirect hop) must pass: strict http(s) syntax, public host, ordinary port.
HRESULT CheckProxyTarget(std::wstring_view url) {
    Target target;
    if (!ParseTarget(url, target) || !IsPublicHost(target.host) || IsServicePort(target.port)) return E_INVALIDARG;
    return S_OK;
}

void AllowPrivateProxyTargetsForTests(bool allow) { g_allowPrivateTargets = allow; }

// ---- Cancellation ------------------------------------------------------------------------------------------------
// A child is cancelled together with its parent; the timer, when there is one, calls Cancel from a thread-pool thread.
Cancellation::Cancellation(Cancellation& parent) : parent_(&parent) { parent.Adopt(this); }

Cancellation::~Cancellation() {
    void* timer = nullptr;
    {
        std::lock_guard lock(mutex_);
        timer = std::exchange(timer_, nullptr);
    }
    if (timer) DeleteTimerQueueTimer(nullptr, timer, INVALID_HANDLE_VALUE); // waits for a callback in progress
    if (parent_) parent_->Release(this);
}

// A child adopted after the parent was cancelled starts out cancelled.
void Cancellation::Adopt(Cancellation* child) {
    std::lock_guard lock(mutex_);
    if (cancelled_) child->cancelled_ = true;
    else children_.push_back(child);
}

void Cancellation::Release(Cancellation* child) {
    std::lock_guard lock(mutex_);
    children_.erase(std::remove(children_.begin(), children_.end(), child), children_.end());
}

// Closing the registered request handles is what wakes up WinHTTP calls blocked in other threads: they fail, and
// Cancelled() then tells the caller why.
void Cancellation::Cancel() {
    std::lock_guard lock(mutex_);
    cancelled_ = true;
    for (void* request : requests_) WinHttpCloseHandle(request);
    requests_.clear();
    for (Cancellation* child : children_) child->Cancel();
}

// A one-shot timer on the default timer queue; a new deadline replaces the previous one, and 0 cancels immediately.
void Cancellation::CancelAfter(DWORD milliseconds) {
    if (!milliseconds) {
        Cancel();
        return;
    }
    void* old = nullptr;
    {
        std::lock_guard lock(mutex_);
        old = std::exchange(timer_, nullptr);
    }
    if (old) DeleteTimerQueueTimer(nullptr, old, INVALID_HANDLE_VALUE);
    HANDLE timer = nullptr;
    if (!CreateTimerQueueTimer(&timer, nullptr, [](void* self, BOOLEAN) { static_cast<Cancellation*>(self)->Cancel(); }, this, milliseconds, 0,
                               WT_EXECUTEONLYONCE)) {
        Cancel();
        return;
    }
    std::lock_guard lock(mutex_);
    timer_ = timer;
}

void Cancellation::ClearDeadline() {
    void* old = nullptr;
    {
        std::lock_guard lock(mutex_);
        old = std::exchange(timer_, nullptr);
    }
    if (old) DeleteTimerQueueTimer(nullptr, old, INVALID_HANDLE_VALUE); // waits for a callback in progress
}

bool Cancellation::Cancelled() const {
    std::lock_guard lock(mutex_);
    return cancelled_;
}

bool Cancellation::Attach(void* request) {
    std::lock_guard lock(mutex_);
    if (cancelled_) return false;
    requests_.push_back(request);
    return true;
}

bool Cancellation::Detach(void* request) {
    std::lock_guard lock(mutex_);
    const auto it = std::find(requests_.begin(), requests_.end(), request);
    if (it == requests_.end()) return false;
    requests_.erase(it);
    return true;
}

// ---- HttpStream --------------------------------------------------------------------------------------------------
// State of one streaming request. The three handles depend on each other and are closed from the request outwards.
struct HttpStream::Impl {
    Handle session{nullptr}, connection{nullptr}, request{nullptr};
    Cancellation* cancel = nullptr;
    DWORD status = 0;
    std::wstring headers;

    // When Cancel() already closed the request handle, Detach fails and the handle must not be closed a second time.
    void Close() {
        if (cancel && request.h && !cancel->Detach(request.h)) request.h = nullptr;
        cancel = nullptr;
        request.Close();
        connection.Close();
        session.Close();
    }
};

HttpStream::HttpStream() : impl_(std::make_unique<Impl>()) {}
HttpStream::~HttpStream() { impl_->Close(); }
void HttpStream::Close() { impl_->Close(); }
DWORD HttpStream::Status() const { return impl_->status; }
const std::wstring& HttpStream::Headers() const { return impl_->headers; }

// Walks the raw header block line by line (the status line is skipped) and returns the value of the first line whose
// name matches, ignoring case and surrounding blanks.
std::wstring HttpStream::Header(std::wstring_view name) const {
    const std::wstring wanted = AsciiLowerCopy(name);
    std::wstring_view text = impl_->headers;
    for (size_t pos = text.find(L'\n'); pos != std::wstring_view::npos && pos + 1 < text.size();) {
        ++pos;
        const size_t end = text.find(L'\n', pos);
        std::wstring_view line = text.substr(pos, end == std::wstring_view::npos ? std::wstring_view::npos : end - pos);
        pos = end;
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.remove_suffix(1);
        const size_t colon = line.find(L':');
        if (colon == std::wstring_view::npos || AsciiLowerCopy(line.substr(0, colon)) != wanted) continue;
        line.remove_prefix(colon + 1);
        while (!line.empty() && (line.front() == L' ' || line.front() == L'\t')) line.remove_prefix(1);
        return std::wstring(line);
    }
    return {};
}

// Proxied stream: the request must first pass the proxy rules, so a public proxy is only ever used for what they allow.
HRESULT HttpStream::Open(const HttpRequest& spec) {
    if (FAILED(CheckProxyRequest(spec))) return E_INVALIDARG;
    return OpenStream(spec);
}

// Download through the system proxy settings with 15 second timeouts; the proxy rules do not apply (no named proxy).
HRESULT HttpStream::OpenDownload(const std::wstring& url, Cancellation& cancel) {
    return OpenStream({.url = url, .timeoutMs = 15000, .cancel = &cancel});
}

// Common part of Open and OpenDownload: connects, sends and reads the status and headers only. The request carries no
// authentication or cookies and follows no redirect, so the caller sees (and validates) the raw answer.
HRESULT HttpStream::OpenStream(const HttpRequest& spec) {
    Impl& m = *impl_;
    m.Close();
    m.status = 0;
    m.headers.clear();
    Target target;
    if (!ParseTarget(spec.url, target)) return E_INVALIDARG;
    // Only the path and query go on the request line: the fragment stays on the client, and a bare query gets a slash.
    std::wstring path(spec.url.substr(target.pathStart));
    if (const auto fragment = path.find(L'#'); fragment != std::wstring::npos) path.resize(fragment);
    if (path.empty() || path.front() == L'?') path.insert(0, 1, L'/');
    const auto fail = [&]() {
        const HRESULT hr = spec.cancel && spec.cancel->Cancelled() ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : LastError();
        m.Close();
        return hr;
    };
    // Named proxy when the request has one, otherwise the automatic (system and WPAD) proxy settings.
    m.session.h = WinHttpOpen(kUserAgent, spec.proxy.empty() ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY : WINHTTP_ACCESS_TYPE_NAMED_PROXY,
                              spec.proxy.empty() ? WINHTTP_NO_PROXY_NAME : spec.proxy.c_str(), WINHTTP_NO_PROXY_BYPASS, 0);
    if (!m.session) return LastError();
    SetTls(m.session.h);
    SetTimeouts(m.session.h, spec.timeoutMs);
    m.connection.h = WinHttpConnect(m.session.h, target.host.c_str(), static_cast<INTERNET_PORT>(target.port), 0);
    if (!m.connection) return fail();
    m.request.h = WinHttpOpenRequest(m.connection.h, spec.method.c_str(), path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, target.https ? WINHTTP_FLAG_SECURE : 0);
    if (!m.request) return fail();
    // Registered with the Cancellation so that Cancel() can abort the blocked calls below by closing the handle.
    if (spec.cancel) {
        if (!spec.cancel->Attach(m.request.h)) {
            m.Close();
            return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        }
        m.cancel = spec.cancel;
    }
    // No credentials of any kind: neither authentication nor cookies are used.
    DWORD option = WINHTTP_DISABLE_AUTHENTICATION | WINHTTP_DISABLE_COOKIES;
    if (!WinHttpSetOption(m.request.h, WINHTTP_OPTION_DISABLE_FEATURE, &option, sizeof(option))) return fail();
    option = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH; // never answer a proxy's NTLM/Negotiate challenge with the user's identity
    WinHttpSetOption(m.request.h, WINHTTP_OPTION_AUTOLOGON_POLICY, &option, sizeof(option));
    option = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!WinHttpSetOption(m.request.h, WINHTTP_OPTION_REDIRECT_POLICY, &option, sizeof(option))) return fail();
    const std::wstring headers = L"Accept: " + (spec.accept.empty() ? std::wstring(L"*/*") : spec.accept) + L"\r\n" + spec.headers;
    if (!WinHttpSendRequest(m.request.h, headers.c_str(), static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(m.request.h, nullptr)) return fail();
    DWORD size = sizeof(m.status);
    if (!WinHttpQueryHeaders(m.request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &m.status,
                             &size, WINHTTP_NO_HEADER_INDEX)) return fail();
    m.headers = QueryText(m.request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF);
    return S_OK;
}

// Reads what has arrived without waiting for a full buffer. read stays 0 with S_OK at the end of the body.
HRESULT HttpStream::Read(void* buffer, DWORD size, DWORD& read) {
    Impl& m = *impl_;
    read = 0;
    if (!m.request) return HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE);
    // WinHttpReadData alone waits until the whole buffer is full (or the body ends): a slow live stream would be held back
    DWORD available = 0;
    if (WinHttpQueryDataAvailable(m.request.h, &available)) {
        if (available == 0) return S_OK;
        if (WinHttpReadData(m.request.h, buffer, std::min(available, size), &read)) return S_OK;
    }
    read = 0;
    return m.cancel && m.cancel->Cancelled() ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : LastError();
}

namespace {
// Redirect hops a proxied request may follow; each hop must pass the proxy rules again.
constexpr int kMaxProxyRedirects = 5;

// Performs one request and reads its whole body (hops counts the redirects already followed). Steps: split the URL,
// open session, connection and request handles, apply the policies, send, read the status, handle the Player's
// special media reads, then collect the body up to maxBytes.
HRESULT SendRequest(const HttpRequest& spec, HttpResult& result, int hops) {
    result = HttpResult{};
    const bool proxied = !spec.proxy.empty();
    std::wstring address(spec.url);
    const size_t maxBytes = spec.maxBytes;
    // WinHttpCrackUrl fills the buffers it is given: a fixed one for the host, pointers into the URL for path and query.
    URL_COMPONENTS parts{sizeof(parts)};
    wchar_t host[256]{};
    parts.lpszHostName = host;
    parts.dwHostNameLength = static_cast<DWORD>(std::size(host));
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(address.c_str(), static_cast<DWORD>(address.size()), 0, &parts)) return LastError();
    if (parts.nScheme != INTERNET_SCHEME_HTTPS && parts.nScheme != INTERNET_SCHEME_HTTP) return E_INVALIDARG;
    if (proxied) { // the host WinHTTP connects to must be the one the rules were checked on
        Target target;
        if (!ParseTarget(spec.url, target) || target.port != parts.nPort || !SameHost(host, target.host)) return E_INVALIDARG;
    }
    std::wstring path(parts.lpszUrlPath ? std::wstring_view(parts.lpszUrlPath, parts.dwUrlPathLength) : std::wstring_view());
    if (parts.lpszExtraInfo) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    // A media link is sent as it was typed: its fragment is dropped, and a bare query gets a leading slash.
    if (spec.mediaRead != HttpRequest::MediaRead::None) {
        if (const auto fragment = path.find(L'#'); fragment != std::wstring::npos) path.resize(fragment);
        if (path.starts_with(L'?')) path.insert(0, 1, L'/');
    }
    if (path.empty()) path = L"/";

    // System proxy (WinHTTP automatic) except on the local network, redirects followed, TLS 1.2 or 1.3 only. With
    // `proxy`, that named proxy instead.
    Handle session(WinHttpOpen(kUserAgent,
                               proxied ? WINHTTP_ACCESS_TYPE_NAMED_PROXY
                               : spec.direct ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               proxied ? spec.proxy.c_str() : WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) return LastError();
    SetTls(session.h);
    SetTimeouts(session.h, spec.timeoutMs);
    Handle connection(WinHttpConnect(session.h, host, parts.nPort, 0));
    if (!connection) return LastError();
    const DWORD flags = parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    Handle request(WinHttpOpenRequest(connection.h, spec.method.c_str(), path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!request) return LastError();
    if (spec.cancel && !spec.cancel->Attach(request.h)) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    const CancelScope cancelScope{spec.cancel, request};
    if (proxied || spec.mediaRead != HttpRequest::MediaRead::None) {
        DWORD disable = WINHTTP_DISABLE_AUTHENTICATION | WINHTTP_DISABLE_COOKIES;
        if (!WinHttpSetOption(request.h, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable))) return LastError();
    }
    if (proxied) {
        DWORD policy = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH; // never answer a proxy's NTLM/Negotiate challenge with the user's identity
        WinHttpSetOption(request.h, WINHTTP_OPTION_AUTOLOGON_POLICY, &policy, sizeof(policy));
        policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER; // redirects are followed below, hop by hop, to public targets only
        if (!WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy))) return LastError();
    }
    // Accept the usual compressed encodings; WinHTTP decodes them, so the body is always plain.
    DWORD decompression = WINHTTP_DECOMPRESSION_FLAG_ALL;
    WinHttpSetOption(request.h, WINHTTP_OPTION_DECOMPRESSION, &decompression, sizeof(decompression));
    // Authenticated request: no redirects, so authorization headers never go to another site.
    if (!spec.headers.empty() && !spec.redirects) {
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
    }
    const std::wstring accept = !spec.accept.empty() ? spec.accept
                                : spec.mediaRead == HttpRequest::MediaRead::None ? L"application/json, */*" : L"*/*";
    const std::wstring headers = L"Accept: " + accept + L"\r\n" + spec.headers;
    if (spec.body.size() > MAXDWORD) return E_INVALIDARG;
    const auto length = static_cast<DWORD>(spec.body.size());
    if (!WinHttpSendRequest(request.h, headers.c_str(), static_cast<DWORD>(-1L),
                            length ? const_cast<char*>(spec.body.data()) : WINHTTP_NO_REQUEST_DATA, length, length, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) return LastError();

    DWORD size = sizeof(result.status);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                             &result.status, &size, WINHTTP_NO_HEADER_INDEX)) return LastError();
    // A proxied redirect is followed here, one hop at a time, and only to a target that passes the public-target rules
    // again. A request that carries headers follows redirects only when it asked for it (HttpRequest::redirects).
    if (proxied && IsRedirect(result.status) && (spec.headers.empty() || spec.redirects) && hops < kMaxProxyRedirects) {
        const std::wstring location = QueryText(request.h, WINHTTP_QUERY_LOCATION);
        const std::wstring next = location.empty() || location.size() > 8192 ? std::wstring() : media::ResolveLink(spec.url, location);
        if (!next.empty() && SUCCEEDED(CheckProxyTarget(next))) {
            HttpRequest follow = spec;
            follow.url = next;
            return SendRequest(follow, result, hops + 1);
        }
    }
    // Player reads: an error status is handed back as it is. For a success the URL reached after redirects is reported
    // in finalUrl (WinHttpQueryOption is called twice, the first call giving the size in bytes).
    if (spec.mediaRead != HttpRequest::MediaRead::None) {
        if (result.status < 200 || result.status >= 300) return S_OK;
        size = 0;
        if (WinHttpQueryOption(request.h, WINHTTP_OPTION_URL, nullptr, &size) || GetLastError() != ERROR_INSUFFICIENT_BUFFER ||
            size < sizeof(wchar_t) || size > 65536) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        std::wstring url(size / sizeof(wchar_t), L'\0');
        if (!WinHttpQueryOption(request.h, WINHTTP_OPTION_URL, url.data(), &size)) return LastError();
        result.finalUrl.assign(url.c_str());
        // Probe: one byte of body proves that the link really delivers data.
        if (spec.mediaRead == HttpRequest::MediaRead::Probe) {
            char byte = 0;
            DWORD read = 0;
            if (!WinHttpReadData(request.h, &byte, 1, &read)) return LastError();
            return read ? S_OK : HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
        }
        if (spec.mediaRead == HttpRequest::MediaRead::Icy) return ReadIcyStream(request.h, result.body);
    }
    // Retry-After as a number of seconds (the date form is ignored), capped at one hour.
    DWORD retry = 0;
    size = sizeof(retry);
    if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RETRY_AFTER | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &retry,
                            &size, WINHTTP_NO_HEADER_INDEX)) result.retryAfter = std::min<DWORD>(retry, 3600);
    // Body loop: a normal request fails with ERROR_FILE_TOO_LARGE when the body would exceed maxBytes, while a Sample
    // read stops quietly after maxBytes (a live stream never ends). No data available means the body is complete.
    const bool sample = spec.mediaRead == HttpRequest::MediaRead::Sample;
    for (;;) {
        if (sample && result.body.size() >= maxBytes) break;
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.h, &available)) return LastError();
        if (!available) break;
        if (sample) available = static_cast<DWORD>(std::min<size_t>(available, maxBytes - result.body.size()));
        else if (result.body.size() + available > maxBytes) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        const size_t offset = result.body.size();
        result.body.resize(offset + available);
        DWORD read = 0;
        if (!WinHttpReadData(request.h, result.body.data() + offset, available, &read)) return LastError();
        result.body.resize(offset + read);
        if (!read) break;
    }
    return S_OK;
}
} // namespace

// Public entry point. Unsafe proxied requests are refused first and a test transport may take over. A cancelled request
// reports ERROR_CANCELLED, because closing the handle makes WinHTTP fail with an unrelated error.
HRESULT HttpSend(const HttpRequest& spec, HttpResult& result) {
    result = HttpResult{};
    if (!spec.proxy.empty()) {
        if (const HRESULT refusal = CheckProxyRequest(spec); FAILED(refusal)) return refusal;
    }
    if (const Transport transport = g_transport.load()) return transport(spec, result);
    const HRESULT hr = SendRequest(spec, result, 0);
    return FAILED(hr) && spec.cancel && spec.cancel->Cancelled() ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : hr;
}

} // namespace maximus_studio::net
