#include <winsock2.h>
#include <ws2tcpip.h>

#include "StreamRelay.h"

#include "IptvUpdate.h"
#include "MediaLinks.h"
#include "Network.h"

#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace maximus_studio::relay {
namespace {

constexpr auto npos = std::string_view::npos;
constexpr auto wnpos = std::wstring_view::npos;

constexpr DWORD kPermitWaitMs = 8000;
constexpr int kMaxRedirects = 5;
constexpr size_t kMaxSessions = 64;
constexpr size_t kChunk = 16 * 1024;
constexpr size_t kProbeBytes = 4096;

std::atomic<DWORD> g_firstByteMs{10000};
std::atomic<DWORD> g_upstreamMs{6000};

// ---- Text helpers ------------------------------------------------------------------------------------------------
char LowerChar(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

std::string LowerCopy(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = LowerChar(c);
    return out;
}

bool EqualsNoCase(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return LowerChar(x) == LowerChar(y); });
}

bool StartsNoCase(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && EqualsNoCase(text.substr(0, prefix.size()), prefix);
}

std::string_view TrimBlanks(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}

bool TokenChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c != 0 && std::string_view("!#$%&'*+-.^_`|~").find(c) != npos);
}

bool IsToken(std::string_view text) { return !text.empty() && std::all_of(text.begin(), text.end(), TokenChar); }

bool IsHexToken(std::string_view text) {
    return text.size() == 32 && std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// Printable ASCII only; anything else becomes '?'.
std::string Narrow(std::wstring_view text, size_t most = 1024) {
    std::string out;
    for (const wchar_t c : text) {
        if (out.size() >= most) break;
        out += c >= 0x20 && c < 0x7F ? static_cast<char>(c) : '?';
    }
    return out;
}

std::wstring Widen(std::string_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (const char c : text) out += static_cast<wchar_t>(static_cast<unsigned char>(c));
    return out;
}

bool PrintableAscii(std::wstring_view text) {
    return std::all_of(text.begin(), text.end(), [](wchar_t c) { return c > L' ' && c < 0x7F; });
}

std::string MediaTypeOf(std::string_view header) {
    header = header.substr(0, header.find(';'));
    return LowerCopy(TrimBlanks(header));
}

// ---- Judgement ---------------------------------------------------------------------------------------------------
bool IsPlaylistType(std::string_view type) { return type.find("mpegurl") != npos; }

bool IsNonMediaType(std::string_view type) {
    static constexpr std::string_view kPrefixes[] = {"text/", "image/", "font/", "multipart/"};
    static constexpr std::string_view kTypes[] = {"application/json", "application/xml", "application/xhtml+xml", "application/javascript",
                                                  "application/x-javascript", "application/pdf", "application/zip",
                                                  "application/x-www-form-urlencoded", "application/problem+json"};
    return std::any_of(std::begin(kPrefixes), std::end(kPrefixes), [&](std::string_view p) { return type.starts_with(p); }) ||
           std::find(std::begin(kTypes), std::end(kTypes), type) != std::end(kTypes);
}

std::string_view SkipBlanks(std::string_view bytes) {
    if (bytes.starts_with("\xEF\xBB\xBF")) bytes.remove_prefix(3);
    while (!bytes.empty() && (bytes.front() == ' ' || bytes.front() == '\t' || bytes.front() == '\r' || bytes.front() == '\n')) bytes.remove_prefix(1);
    return bytes;
}

// No audio or video container starts with '<': a page, whatever the proxy says it is.
bool LooksLikeMarkup(std::string_view bytes) {
    bytes = SkipBlanks(bytes);
    return !bytes.empty() && bytes.front() == '<';
}

bool StartsPlaylist(std::string_view bytes) { return StartsNoCase(SkipBlanks(bytes), "#EXTM3U"); }

HRESULT Win32Error(DWORD error) { return HRESULT_FROM_WIN32(error); }

// ---- Base64url ---------------------------------------------------------------------------------------------------
constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

int Base64Value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-') return 62;
    if (c == '_') return 63;
    return -1;
}

// ---- Playlist rewriting ------------------------------------------------------------------------------------------
struct Mapper {
    std::wstring_view base;
    std::string_view prefix;

    std::optional<std::string> operator()(std::string_view uri) const {
        if (uri.empty() || uri.size() > kMaxUrlBytes) return std::nullopt;
        std::wstring resolved = media::ResolveLink(base, net::Utf8ToWide(uri));
        if (const size_t hash = resolved.find(L'#'); hash != wnpos) resolved.resize(hash);
        if (resolved.empty() || resolved.size() > kMaxUrlBytes || !media::IsWebLink(resolved) || !PrintableAscii(resolved)) return std::nullopt;
        std::string address;
        for (const wchar_t c : resolved) address += static_cast<char>(c);
        return std::string(prefix) + Base64UrlEncode(address) + "/" + FileNameHint(resolved);
    }
};

// A tag with attributes: only the quoted URI and SERVER-URI values change.
void RewriteTag(std::string_view tag, const Mapper& map, std::string& out) {
    const size_t colon = tag.find(':');
    if (colon == npos) {
        out += tag;
        return;
    }
    out.append(tag, 0, colon + 1);
    size_t pos = colon + 1;
    while (pos < tag.size()) {
        const size_t stop = tag.find_first_of("=,", pos);
        if (stop == npos) {
            out.append(tag, pos, npos);
            return;
        }
        if (tag[stop] == ',') {
            out.append(tag, pos, stop + 1 - pos);
            pos = stop + 1;
            continue;
        }
        const std::string_view name = tag.substr(pos, stop - pos);
        const size_t valueStart = stop + 1;
        if (valueStart < tag.size() && tag[valueStart] == '"') {
            const size_t close = tag.find('"', valueStart + 1);
            if (close == npos) {
                out.append(tag, pos, npos);
                return;
            }
            const std::string_view value = tag.substr(valueStart + 1, close - valueStart - 1);
            out.append(tag, pos, valueStart + 1 - pos);
            const auto mapped = name == "URI" || name == "SERVER-URI" ? map(value) : std::nullopt;
            out += mapped ? std::string_view(*mapped) : value;
            out += '"';
            pos = close + 1;
        } else {
            const size_t end = tag.find(',', valueStart);
            const size_t until = end == npos ? tag.size() : end;
            out.append(tag, pos, until - pos);
            pos = until;
        }
        if (pos < tag.size() && tag[pos] == ',') {
            out += ',';
            ++pos;
        }
    }
}

void RewriteLine(std::string_view line, const Mapper& map, std::string& out) {
    const size_t first = line.find_first_not_of(" \t\r");
    if (first == npos) { // blank, the CR of a CRLF included
        out += line;
        return;
    }
    const size_t last = line.find_last_not_of(" \t\r");
    const std::string_view content = line.substr(first, last - first + 1);
    if (content.front() == '#') {
        out.append(line.substr(0, first));
        if (content.starts_with("#EXT-X-")) RewriteTag(content, map, out);
        else out += content;
        out += line.substr(last + 1);
        return;
    }
    out.append(line.substr(0, first));
    if (const auto mapped = map(content)) out += *mapped;
    else out += content;
    out.append(line.substr(last + 1));
}

// ---- Request parsing ---------------------------------------------------------------------------------------------
bool ValidRange(std::string_view value) {
    if (!value.starts_with("bytes=") || value.size() < 8 || value.size() > 70) return false;
    return std::all_of(value.begin() + 6, value.end(), [](char c) { return (c >= '0' && c <= '9') || c == '-' || c == ',' || c == ' '; });
}

} // namespace

std::string Base64UrlEncode(std::string_view bytes) {
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    const auto at = [&](size_t i) { return static_cast<unsigned>(static_cast<unsigned char>(bytes[i])); };
    size_t i = 0;
    for (; i + 2 < bytes.size(); i += 3) {
        const unsigned v = (at(i) << 16) | (at(i + 1) << 8) | at(i + 2);
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
        out += kAlphabet[v & 63];
    }
    if (bytes.size() - i == 1) {
        const unsigned v = at(i) << 16;
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
    } else if (bytes.size() - i == 2) {
        const unsigned v = (at(i) << 16) | (at(i + 1) << 8);
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
    }
    return out;
}

bool Base64UrlDecode(std::string_view text, std::string& bytes) {
    bytes.clear();
    if (text.size() % 4 == 1) return false;
    bytes.reserve(text.size() / 4 * 3 + 2);
    unsigned accumulator = 0;
    int bits = 0;
    for (const char c : text) {
        const int value = Base64Value(c);
        if (value < 0) {
            bytes.clear();
            return false;
        }
        accumulator = (accumulator << 6) | static_cast<unsigned>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes += static_cast<char>((accumulator >> bits) & 0xFF);
            accumulator &= (1u << bits) - 1;
        }
    }
    if (accumulator != 0) { // the unused bits of the last character must be zero: one text per content
        bytes.clear();
        return false;
    }
    return true;
}

std::string FileNameHint(std::wstring_view url) {
    size_t start = url.find(L"://");
    start = start == wnpos ? 0 : start + 3;
    const size_t slash = url.find(L'/', start);
    std::string name;
    if (slash != wnpos) {
        std::wstring_view path = url.substr(slash);
        path = path.substr(0, path.find_first_of(L"?#"));
        const std::wstring_view last = path.substr(path.rfind(L'/') + 1);
        const auto hex = [](wchar_t c) { return c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : c >= L'A' && c <= L'F' ? c - L'A' + 10 : -1; };
        for (size_t i = 0; i < last.size(); ++i) {
            wchar_t c = last[i];
            if (c == L'%' && i + 2 < last.size() + 0 && hex(last[i + 1]) >= 0 && hex(last[i + 2]) >= 0) {
                c = static_cast<wchar_t>(hex(last[i + 1]) * 16 + hex(last[i + 2]));
                i += 2;
            }
            if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'.' || c == L'_' || c == L'-')
                name += static_cast<char>(c);
        }
    }
    name.erase(0, name.find_first_not_of('.') == npos ? name.size() : name.find_first_not_of('.'));
    if (name.size() > 64) name.erase(0, name.size() - 64);
    return name.empty() ? std::string("stream") : name;
}

int ParseRequest(std::string_view head, unsigned port, Request& request) {
    request = Request{};
    if (head.size() > kMaxHeaderBytes) return 431;
    if (head.size() < 4 || !head.ends_with("\r\n\r\n")) return 400;
    const size_t lineEnd = head.find("\r\n");
    const std::string_view line = head.substr(0, lineEnd);
    const size_t space1 = line.find(' ');
    const size_t space2 = space1 == npos ? npos : line.find(' ', space1 + 1);
    if (space1 == npos || space2 == npos || line.find(' ', space2 + 1) != npos) return 400;
    const std::string_view method = line.substr(0, space1), target = line.substr(space1 + 1, space2 - space1 - 1), version = line.substr(space2 + 1);
    if (!IsToken(method) || target.empty() || target.front() != '/' || (version != "HTTP/1.1" && version != "HTTP/1.0")) return 400;
    if (std::any_of(target.begin(), target.end(), [](char c) { return static_cast<unsigned char>(c) <= 0x20 || static_cast<unsigned char>(c) >= 0x7F; })) return 400;

    bool hostSeen = false, origin = false;
    std::string_view host;
    size_t pos = lineEnd + 2;
    for (;;) {
        const size_t end = head.find("\r\n", pos);
        if (end == npos) return 400;
        const std::string_view header = head.substr(pos, end - pos);
        pos = end + 2;
        if (header.empty()) break;
        if (header.front() == ' ' || header.front() == '\t') return 400; // obsolete line folding
        const size_t colon = header.find(':');
        if (colon == npos || !IsToken(header.substr(0, colon))) return 400;
        const std::string_view name = header.substr(0, colon), value = TrimBlanks(header.substr(colon + 1));
        if (std::any_of(value.begin(), value.end(), [](char c) { return (static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == 0x7F; })) return 400;
        if (EqualsNoCase(name, "host")) {
            if (hostSeen) return 400;
            hostSeen = true;
            host = value;
        } else if (EqualsNoCase(name, "origin")) {
            origin = true;
        } else if (EqualsNoCase(name, "range")) {
            if (request.range.empty() && ValidRange(value)) request.range = std::string(value);
        } else if (EqualsNoCase(name, "icy-metadata")) {
            if (value == "1") request.icy = true;
        } else if (EqualsNoCase(name, "transfer-encoding") || (EqualsNoCase(name, "content-length") && value != "0")) {
            return 400; // a GET or HEAD has no body
        }
    }
    if (pos != head.size()) return 400;
    if (method != "GET" && method != "HEAD") return 405;
    if (origin) return 403;
    if (!hostSeen) return 400;
    if (host != "127.0.0.1:" + std::to_string(port)) return 403;
    request.head = method == "HEAD";

    std::string_view path = target.substr(0, target.find('?'));
    path.remove_prefix(1);
    const size_t slash1 = path.find('/');
    const std::string_view token = path.substr(0, slash1);
    if (!IsHexToken(token)) return 404;
    if (slash1 == npos) return 404;
    path.remove_prefix(slash1 + 1);
    const size_t slash2 = path.find('/');
    const std::string_view encoded = path.substr(0, slash2);
    if (slash2 != npos && path.find('/', slash2 + 1) != npos) return 404; // token, address, hint
    std::string address;
    if (encoded.empty() || encoded.size() > kMaxUrlBytes * 4 / 3 + 4 || !Base64UrlDecode(encoded, address) || address.empty() ||
        address.size() > kMaxUrlBytes)
        return 404;
    request.url = Widen(address);
    if (!PrintableAscii(request.url)) return 404;
    if (FAILED(net::CheckProxyTarget(request.url))) return 403;
    request.token = std::string(token);
    return 0;
}

std::string RewritePlaylist(std::string_view playlist, std::wstring_view base, std::string_view prefix) {
    const Mapper map{base, prefix};
    std::string out;
    out.reserve(playlist.size() + playlist.size() / 2);
    if (playlist.starts_with("\xEF\xBB\xBF")) {
        out.append(playlist.substr(0, 3));
        playlist.remove_prefix(3);
    }
    for (size_t pos = 0; pos < playlist.size();) {
        const size_t newline = playlist.find('\n', pos);
        const size_t end = newline == npos ? playlist.size() : newline;
        RewriteLine(playlist.substr(pos, end - pos), map, out);
        if (newline == npos) break;
        out += '\n';
        pos = newline + 1;
    }
    return out;
}

Judgement Judge(DWORD status, bool proxyAuthenticate, std::string_view contentType, std::string_view firstBytes, bool bodyExpected) {
    if (proxyAuthenticate || status == 407) return Judgement::Strong;
    if (status >= 400) {
        // The origin's own answers (not found, gone, unauthorized, range) come back as they are; the rest looks like a
        // proxy that refuses, is blocked or breaks.
        return status == 401 || status == 404 || status == 410 || status == 416 ? Judgement::Pass : Judgement::Weak;
    }
    if (status < 200 || status >= 300) return Judgement::Pass;
    const std::string type = MediaTypeOf(contentType);
    if (bodyExpected && LooksLikeMarkup(firstBytes)) return Judgement::Weak;
    if (IsPlaylistType(type) || (bodyExpected && StartsPlaylist(firstBytes))) return Judgement::Playlist;
    return IsNonMediaType(type) ? Judgement::Weak : Judgement::Pass;
}

namespace {

// ---- One request through one proxy -------------------------------------------------------------------------------
enum class Outcome { Ready, Strong, Weak, Refused, Stopped, Busy };

// Members are destroyed in reverse order: the stream is closed before its cancellation goes and the permit comes back.
struct Fetched {
    proxy::Permit permit;
    std::unique_ptr<net::Cancellation> cancel;
    net::HttpStream stream;
    DWORD status = 0;
    std::wstring finalUrl;
    std::string type; // Content-Type as received
    std::string first;
    bool complete = false; // the body ends within `first`
    bool emptyBody = false; // Content-Length: 0
    Judgement judgement = Judgement::Pass;
};

struct FetchSpec {
    std::wstring url;
    bool head = false;
    std::wstring headers;
    size_t firstBytes = 16;
    bool relay = true;
    net::Cancellation* parent = nullptr;
};

bool IsRedirectStatus(DWORD status) { return status == 301 || status == 302 || status == 303 || status == 307 || status == 308; }

bool CertificateError(HRESULT hr) {
    switch (HRESULT_CODE(hr)) {
    case ERROR_WINHTTP_SECURE_CERT_DATE_INVALID:
    case ERROR_WINHTTP_SECURE_CERT_CN_INVALID:
    case ERROR_WINHTTP_SECURE_INVALID_CA:
    case ERROR_WINHTTP_SECURE_CERT_REV_FAILED:
    case ERROR_WINHTTP_SECURE_CHANNEL_ERROR:
    case ERROR_WINHTTP_SECURE_INVALID_CERT:
    case ERROR_WINHTTP_SECURE_CERT_REVOKED:
    case ERROR_WINHTTP_SECURE_FAILURE:
    case ERROR_WINHTTP_SECURE_CERT_WRONG_USAGE: return true;
    default: return false;
    }
}

// A broken proxy is a strong fault. A certificate that does not verify, or a status line WinHTTP cannot read ("ICY 200 OK"
// of an old Shoutcast origin: a proxy that answers nothing at all looks the same), may as well be the origin's own.
Outcome Failed(HRESULT hr, net::Cancellation& parent) {
    if (parent.Cancelled()) return Outcome::Stopped;
    if (hr == E_INVALIDARG) return Outcome::Refused;
    return CertificateError(hr) || HRESULT_CODE(hr) == ERROR_WINHTTP_INVALID_SERVER_RESPONSE ? Outcome::Weak : Outcome::Strong;
}

bool BodyExpected(DWORD status, bool head) { return !head && status >= 200 && status != 204 && status != 205 && status != 304; }

Outcome Fetch(const std::wstring& proxyAddress, const FetchSpec& spec, Fetched& up) {
    up.permit = proxy::AcquirePermit(spec.relay, kPermitWaitMs, spec.parent);
    if (!up.permit) return spec.parent->Cancelled() ? Outcome::Stopped : Outcome::Busy;
    up.cancel = std::make_unique<net::Cancellation>(*spec.parent);
    up.cancel->CancelAfter(g_firstByteMs);

    std::wstring url = spec.url;
    bool authenticate = false;
    for (int hop = 0;; ++hop) {
        net::HttpRequest request;
        request.method = spec.head ? L"HEAD" : L"GET";
        request.url = url;
        request.proxy = proxyAddress;
        request.accept = L"*/*";
        request.headers = spec.headers;
        request.timeoutMs = g_upstreamMs;
        request.cancel = up.cancel.get();
        if (const HRESULT hr = up.stream.Open(request); FAILED(hr)) return Failed(hr, *spec.parent);
        up.status = up.stream.Status();
        authenticate = !up.stream.Header(L"Proxy-Authenticate").empty();
        if (!IsRedirectStatus(up.status) || authenticate) break;
        const std::wstring location = up.stream.Header(L"Location");
        if (hop >= kMaxRedirects || location.empty()) return Outcome::Weak;
        std::wstring next = media::ResolveLink(url, location);
        if (const size_t hash = next.find(L'#'); hash != wnpos) next.resize(hash);
        if (next.empty() || !media::IsWebLink(next) || FAILED(net::CheckProxyTarget(next))) return Outcome::Weak; // a captive portal's detour
        url = std::move(next);
    }
    up.finalUrl = url;
    up.type = Narrow(up.stream.Header(L"Content-Type"), 256);
    up.emptyBody = up.stream.Header(L"Content-Length") == L"0";

    const bool body = BodyExpected(up.status, spec.head) && up.status < 300;
    if (body) {
        std::vector<char> buffer(kChunk);
        while (up.first.size() < spec.firstBytes && !up.complete) {
            DWORD got = 0;
            if (const HRESULT hr = up.stream.Read(buffer.data(), static_cast<DWORD>(buffer.size()), got); FAILED(hr)) return Failed(hr, *spec.parent);
            if (got == 0) up.complete = true;
            else up.first.append(buffer.data(), got);
        }
        if (up.first.empty() && !up.emptyBody) return Outcome::Weak; // closed before the first byte
    }
    up.judgement = Judge(up.status, authenticate, up.type, up.first, body);
    if (up.judgement == Judgement::Strong) return Outcome::Strong;
    if (up.judgement == Judgement::Weak) return Outcome::Weak;
    up.cancel->ClearDeadline();
    return Outcome::Ready;
}

std::optional<proxy::Proxy> Choose(std::wstring_view country, bool https, const std::vector<std::wstring>& excluded, std::wstring_view sticky) {
    if (!proxy::Enabled()) return std::nullopt;
    const std::vector<proxy::Proxy> list = proxy::Working(country);
    const auto usable = [&](const proxy::Proxy& p) {
        return (!https || p.https) && std::find(excluded.begin(), excluded.end(), p.address) == excluded.end();
    };
    if (!sticky.empty()) {
        for (const proxy::Proxy& p : list)
            if (p.address == sticky && usable(p)) return p;
    }
    for (const proxy::Proxy& p : list)
        if (usable(p)) return p;
    return std::nullopt;
}

bool IsHttps(std::wstring_view url) { return url.size() > 8 && (url[4] == L's' || url[4] == L'S'); }

// The address of an http(s) stream, ready for the proxy rules; empty when refused.
HRESULT CleanTarget(std::wstring_view url, std::wstring& clean) {
    clean.clear();
    while (!url.empty() && (url.front() == L' ' || url.front() == L'\t')) url.remove_prefix(1);
    while (!url.empty() && (url.back() == L' ' || url.back() == L'\t')) url.remove_suffix(1);
    if (url.empty() || url.size() > 4 * kMaxUrlBytes) return E_INVALIDARG;
    std::wstring resolved = media::ResolveLink({}, url);
    if (const size_t hash = resolved.find(L'#'); hash != wnpos) resolved.resize(hash);
    if (resolved.empty() || resolved.size() > kMaxUrlBytes || !media::IsWebLink(resolved) || !PrintableAscii(resolved)) return E_INVALIDARG;
    if (FAILED(net::CheckProxyTarget(resolved))) return E_INVALIDARG;
    clean = std::move(resolved);
    return S_OK;
}

std::string RandomToken() {
    BYTE bytes[16]{};
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
    static constexpr char hex[] = "0123456789abcdef";
    std::string token;
    for (const BYTE b : bytes) {
        token += hex[b >> 4];
        token += hex[b & 15];
    }
    return token;
}

bool SameToken(std::string_view a, std::string_view b) {
    unsigned difference = a.size() != b.size();
    for (size_t i = 0; i < a.size() && i < b.size(); ++i) difference |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return difference == 0;
}

const char* Reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 300: return "Multiple Choices";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 303: return "See Other";
    case 304: return "Not Modified";
    case 307: return "Temporary Redirect";
    case 308: return "Permanent Redirect";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 410: return "Gone";
    case 416: return "Range Not Satisfiable";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return status < 300 ? "OK" : status < 400 ? "Redirection" : status < 500 ? "Client Error" : "Server Error";
    }
}

// Calls `visit(lowerName, value)` for each header line of a raw header block (the status line is skipped).
template <class Visit>
void ForEachHeader(std::wstring_view raw, Visit&& visit) {
    size_t pos = raw.find(L'\n');
    while (pos != wnpos && pos + 1 < raw.size()) {
        ++pos;
        const size_t end = raw.find(L'\n', pos);
        std::wstring_view line = raw.substr(pos, end == wnpos ? wnpos : end - pos);
        pos = end;
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.remove_suffix(1);
        const size_t colon = line.find(L':');
        if (colon == wnpos || colon == 0) continue;
        std::string name = LowerCopy(Narrow(line.substr(0, colon), 64));
        std::wstring_view value = line.substr(colon + 1);
        while (!value.empty() && (value.front() == L' ' || value.front() == L'\t')) value.remove_prefix(1);
        visit(name, Narrow(value, 1024));
    }
}

std::optional<unsigned long long> ParseLength(std::string_view text) {
    if (text.empty() || text.size() > 18) return std::nullopt;
    unsigned long long value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10 + static_cast<unsigned>(c - '0');
    }
    return value;
}

// The answer to the client: the status, the headers worth passing on (never the hop-by-hop ones), `Connection: close`.
// `rewritten`: a playlist whose bytes changed, so the headers about the original bytes go.
std::string BuildHead(const Fetched& up, int status, std::optional<size_t> length, bool rewritten) {
    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + Reason(status) + "\r\n";
    bool lengthSent = false;
    ForEachHeader(up.stream.Headers(), [&](const std::string& name, const std::string& value) {
        if (value.empty()) return;
        const bool icy = name.starts_with("icy-") || name.starts_with("ice-");
        const bool plain = name == "content-type" || name == "cache-control" || name == "expires" || name == "retry-after";
        const bool about = name == "content-range" || name == "accept-ranges" || name == "etag" || name == "last-modified" || name == "content-encoding";
        if (icy || plain || (about && !rewritten)) {
            head += name + ": " + value + "\r\n";
        } else if (name == "content-length" && !lengthSent) {
            if (length) {
                head += "Content-Length: " + std::to_string(*length) + "\r\n";
                lengthSent = true;
            } else if (!rewritten && ParseLength(value)) {
                head += "Content-Length: " + value + "\r\n";
                lengthSent = true;
            }
        }
    });
    if (length && !lengthSent) head += "Content-Length: " + std::to_string(*length) + "\r\n";
    head += "Connection: close\r\n\r\n";
    return head;
}

bool HasIcyHeaders(const Fetched& up) {
    bool found = false;
    ForEachHeader(up.stream.Headers(), [&](const std::string& name, const std::string&) {
        if (name.starts_with("icy-") || name.starts_with("ice-")) found = true;
    });
    return found;
}

// ---- The server --------------------------------------------------------------------------------------------------
class Server {
public:
    ~Server() { Stop(); }
    Server() = default;
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    HRESULT Start() {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return E_FAIL;
        winsock_ = true;
        const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == INVALID_SOCKET) return Fail();
        const BOOL exclusive = TRUE;
        setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // never INADDR_ANY: nothing but this computer can connect
        local.sin_port = 0;
        int length = sizeof(local);
        if (bind(listener, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0 || listen(listener, 16) != 0 ||
            getsockname(listener, reinterpret_cast<sockaddr*>(&local), &length) != 0) {
            const HRESULT hr = Fail();
            closesocket(listener);
            return hr;
        }
        listener_ = listener;
        port_ = ntohs(local.sin_port);
        acceptor_ = std::thread([this] { Accept(); });
        return S_OK;
    }

    // Never waits for a client or a proxy: the upstream requests are aborted, the sockets shut down.
    void Stop() {
        stopping_ = true;
        cancel_.Cancel();
        if (acceptor_.joinable()) acceptor_.join();
        if (listener_ != INVALID_SOCKET) {
            closesocket(listener_);
            listener_ = INVALID_SOCKET;
        }
        std::list<std::unique_ptr<Client>> clients;
        {
            std::lock_guard lock(mutex_);
            for (const auto& client : clients_)
                if (client->socket != INVALID_SOCKET) shutdown(client->socket, SD_BOTH);
            clients.swap(clients_);
        }
        for (const auto& client : clients)
            if (client->thread.joinable()) client->thread.join();
        if (winsock_) {
            WSACleanup();
            winsock_ = false;
        }
    }

    unsigned short Port() const { return port_; }

    std::string NewSession(std::wstring_view country) {
        std::string token = RandomToken();
        if (token.empty()) return token;
        std::lock_guard lock(mutex_);
        if (sessions_.size() >= kMaxSessions) {
            const auto oldest = std::min_element(sessions_.begin(), sessions_.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
            sessions_.erase(oldest);
        }
        sessions_[token] = Session{std::wstring(country), {}, ++clock_};
        return token;
    }

private:
    struct Session {
        std::wstring country;
        std::wstring proxy; // the proxy that worked: the same exit address for every segment of an HLS stream
        ULONGLONG used = 0; // value of clock_ at the last use: the oldest session goes first, whatever the timer resolution
    };
    struct Client {
        SOCKET socket = INVALID_SOCKET;
        std::thread thread;
        bool done = false;
    };

    HRESULT Fail() {
        const int error = WSAGetLastError();
        const HRESULT hr = error ? Win32Error(static_cast<DWORD>(error)) : E_FAIL;
        if (winsock_) {
            WSACleanup();
            winsock_ = false;
        }
        return hr;
    }

    void Accept() {
        while (!stopping_) {
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(listener_, &ready);
            timeval wait{0, 100 * 1000};
            const int count = select(0, &ready, nullptr, nullptr, &wait);
            Reap();
            if (count <= 0) continue;
            const SOCKET socket = accept(listener_, nullptr, nullptr);
            if (socket == INVALID_SOCKET) continue;
            const BOOL nodelay = TRUE;
            setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
            u_long nonBlocking = 1; // every wait is a select with a short timeout: a stuck client never blocks Stop()
            ioctlsocket(socket, FIONBIO, &nonBlocking);
            std::lock_guard lock(mutex_);
            const auto live = static_cast<size_t>(std::count_if(clients_.begin(), clients_.end(), [](const auto& c) { return !c->done; }));
            if (stopping_ || live >= kMaxClients) {
                static constexpr char busy[] = "HTTP/1.1 503 Service Unavailable\r\nRetry-After: 1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                send(socket, busy, static_cast<int>(sizeof(busy) - 1), 0);
                closesocket(socket);
                continue;
            }
            auto client = std::make_unique<Client>();
            client->socket = socket;
            Client* raw = client.get();
            client->thread = std::thread([this, raw] { Serve(*raw); });
            clients_.push_back(std::move(client));
        }
    }

    // Joins the threads of the finished connections.
    void Reap() {
        std::vector<std::unique_ptr<Client>> finished;
        {
            std::lock_guard lock(mutex_);
            for (auto it = clients_.begin(); it != clients_.end();) {
                if ((*it)->done) {
                    finished.push_back(std::move(*it));
                    it = clients_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const auto& client : finished)
            if (client->thread.joinable()) client->thread.join();
    }

    void Serve(Client& client) {
        try {
            Handle(client.socket);
        } catch (...) {
        }
        std::lock_guard lock(mutex_);
        closesocket(client.socket);
        client.socket = INVALID_SOCKET;
        client.done = true;
    }

    bool SendAll(SOCKET socket, std::string_view data) {
        while (!data.empty()) {
            if (stopping_) return false;
            const int sent = send(socket, data.data(), static_cast<int>(std::min<size_t>(data.size(), 64 * 1024)), 0);
            if (sent > 0) {
                data.remove_prefix(static_cast<size_t>(sent));
                continue;
            }
            if (sent == 0 || WSAGetLastError() != WSAEWOULDBLOCK) return false;
            // A client that does not read (a paused player) holds its place without blocking Shutdown: look again soon
            fd_set writable;
            FD_ZERO(&writable);
            FD_SET(socket, &writable);
            timeval wait{0, 100 * 1000};
            if (select(0, nullptr, &writable, nullptr, &wait) < 0) return false;
        }
        return true;
    }

    // After the answer: tell the client it is complete and wait (briefly) for it to hang up, so that a reset does not
    // destroy what it did not read yet.
    void Finish(SOCKET socket) {
        shutdown(socket, SD_SEND);
        const ULONGLONG deadline = GetTickCount64() + 500;
        char sink[512];
        while (!stopping_ && GetTickCount64() < deadline) {
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(socket, &ready);
            timeval wait{0, 50 * 1000};
            const int count = select(0, &ready, nullptr, nullptr, &wait);
            if (count < 0) break;
            if (count > 0 && recv(socket, sink, sizeof(sink), 0) <= 0) break;
        }
    }

    void Reply(SOCKET socket, int status, std::string_view extra = {}) {
        std::string head = "HTTP/1.1 " + std::to_string(status) + " " + Reason(status) + "\r\n";
        head += extra;
        head += "Content-Length: 0\r\nConnection: close\r\n\r\n";
        SendAll(socket, head);
        Finish(socket);
    }

    // The head of the request within kHeaderTimeoutMs in all (a client that trickles bytes gets no more time).
    bool ReadHead(SOCKET socket, std::string& head, int& status) {
        status = 0;
        const ULONGLONG deadline = GetTickCount64() + kHeaderTimeoutMs;
        char buffer[4096];
        while (!stopping_) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                status = 408;
                return false;
            }
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(socket, &ready);
            const ULONGLONG left = std::min<ULONGLONG>(deadline - now, 200);
            timeval wait{0, static_cast<long>(left * 1000)};
            const int count = select(0, &ready, nullptr, nullptr, &wait);
            if (count < 0) return false;
            if (count == 0) continue;
            const int received = recv(socket, buffer, sizeof(buffer), 0);
            if (received <= 0) return false; // hung up
            const size_t before = head.size();
            head.append(buffer, static_cast<size_t>(received));
            const size_t from = before >= 3 ? before - 3 : 0;
            if (const size_t end = head.find("\r\n\r\n", from); end != std::string::npos) {
                if (end + 4 > kMaxHeaderBytes) {
                    status = 431;
                    return false;
                }
                head.resize(end + 4);
                return true;
            }
            if (head.size() >= kMaxHeaderBytes) {
                status = 431;
                return false;
            }
        }
        return false;
    }

    void Handle(SOCKET socket) {
        std::string head;
        int status = 0;
        if (!ReadHead(socket, head, status)) {
            if (status) Reply(socket, status);
            return;
        }
        Request request;
        status = ParseRequest(head, port_, request);
        if (status) {
            Reply(socket, status, status == 405 ? "Allow: GET, HEAD\r\n" : "");
            return;
        }
        Session session;
        if (!Lookup(request.token, session)) {
            Reply(socket, 404);
            return;
        }
        if (!proxy::Enabled()) {
            Reply(socket, 403);
            return;
        }
        Relay(socket, request, session);
    }

    bool Lookup(const std::string& token, Session& session) {
        std::lock_guard lock(mutex_);
        bool found = false;
        for (auto& [key, value] : sessions_) {
            if (!SameToken(key, token)) continue;
            value.used = ++clock_;
            session = value;
            found = true;
        }
        return found;
    }

    std::wstring Sticky(const std::string& token) {
        std::lock_guard lock(mutex_);
        const auto it = sessions_.find(token);
        return it == sessions_.end() ? std::wstring() : it->second.proxy;
    }

    void Remember(const std::string& token, const std::wstring& address) {
        std::lock_guard lock(mutex_);
        if (const auto it = sessions_.find(token); it != sessions_.end()) it->second.proxy = address;
    }

    void Forget(const std::string& token, const std::wstring& address) {
        std::lock_guard lock(mutex_);
        if (const auto it = sessions_.find(token); it != sessions_.end() && it->second.proxy == address) it->second.proxy.clear();
    }

    void Relay(SOCKET socket, const Request& request, const Session& session) {
        std::wstring headers;
        if (!request.range.empty()) headers += L"Range: " + Widen(request.range) + L"\r\n";
        if (request.icy) headers += L"Icy-MetaData: 1\r\n";
        const bool https = IsHttps(request.url);
        std::vector<std::wstring> excluded, doubtful;
        for (int attempt = 0; attempt < kMaxTries && !stopping_; ++attempt) {
            const auto chosen = Choose(session.country, https, excluded, Sticky(request.token));
            if (!chosen) break;
            FetchSpec spec;
            spec.url = request.url;
            spec.head = request.head;
            spec.headers = headers;
            spec.parent = &cancel_;
            Fetched up;
            switch (Fetch(chosen->address, spec, up)) {
            case Outcome::Stopped: return;
            case Outcome::Busy: Reply(socket, 503, "Retry-After: 2\r\n"); return;
            case Outcome::Refused: Reply(socket, 403); return;
            case Outcome::Strong:
                proxy::Report(chosen->address, false);
                Forget(request.token, chosen->address);
                excluded.push_back(chosen->address);
                continue;
            case Outcome::Weak:
                doubtful.push_back(chosen->address);
                excluded.push_back(chosen->address);
                Forget(request.token, chosen->address);
                continue;
            case Outcome::Ready: break;
            }
            for (const std::wstring& address : doubtful) proxy::Report(address, false); // somebody else got through: they were at fault
            proxy::Report(chosen->address, true);
            Remember(request.token, chosen->address);
            Deliver(socket, request, *chosen, up);
            return;
        }
        if (!stopping_) Reply(socket, 502);
    }

    void Deliver(SOCKET socket, const Request& request, const proxy::Proxy& chosen, Fetched& up) {
        const bool body = BodyExpected(up.status, request.head);
        if (up.judgement == Judgement::Playlist && body) {
            DeliverPlaylist(socket, request, chosen, up);
            return;
        }
        // A HEAD request for a playlist: its length would be the unrewritten one.
        const bool unsure = up.judgement == Judgement::Playlist;
        if (!SendAll(socket, BuildHead(up, up.status, std::nullopt, unsure))) return;
        if (!body) {
            Finish(socket);
            return;
        }
        std::optional<unsigned long long> expected;
        if (up.status == 200 || up.status == 206) expected = ParseLength(Narrow(up.stream.Header(L"Content-Length"), 24));
        unsigned long long sent = up.first.size();
        if (!up.first.empty() && !SendAll(socket, up.first)) return;
        std::vector<char> buffer(kChunk);
        while (!up.complete) {
            DWORD got = 0;
            if (const HRESULT hr = up.stream.Read(buffer.data(), static_cast<DWORD>(buffer.size()), got); FAILED(hr)) {
                Lost(request, chosen);
                return;
            }
            if (got == 0) break;
            if (!SendAll(socket, std::string_view(buffer.data(), got))) return; // the client is gone
            sent += got;
        }
        if (expected && sent < *expected) { // the proxy closed a download early
            Lost(request, chosen);
            return;
        }
        Finish(socket);
    }

    // The proxy died in the middle of the stream: the next request goes to another one.
    void Lost(const Request& request, const proxy::Proxy& chosen) {
        if (stopping_) return;
        proxy::Report(chosen.address, false);
        Forget(request.token, chosen.address);
    }

    void DeliverPlaylist(SOCKET socket, const Request& request, const proxy::Proxy& chosen, Fetched& up) {
        std::string playlist = up.first;
        std::vector<char> buffer(kChunk);
        while (!up.complete) {
            if (playlist.size() > kMaxPlaylistBytes) break;
            DWORD got = 0;
            if (const HRESULT hr = up.stream.Read(buffer.data(), static_cast<DWORD>(buffer.size()), got); FAILED(hr)) {
                Lost(request, chosen);
                if (!stopping_) Reply(socket, 502);
                return;
            }
            if (got == 0) break;
            playlist.append(buffer.data(), got);
        }
        const std::string encoding = LowerCopy(Narrow(up.stream.Header(L"Content-Encoding"), 32));
        if (playlist.size() > kMaxPlaylistBytes || (!encoding.empty() && encoding != "identity")) {
            Reply(socket, 502); // cannot be rewritten: the proxy is not at fault
            return;
        }
        const std::string prefix = "http://127.0.0.1:" + std::to_string(port_) + "/" + request.token + "/";
        const std::string rewritten = RewritePlaylist(playlist, up.finalUrl, prefix);
        std::string answer = BuildHead(up, 200, rewritten.size(), true);
        answer += rewritten;
        if (SendAll(socket, answer)) Finish(socket);
    }

    std::mutex mutex_;
    std::map<std::string, Session> sessions_;
    ULONGLONG clock_ = 0;
    std::list<std::unique_ptr<Client>> clients_;
    std::atomic<bool> stopping_{false};
    SOCKET listener_ = INVALID_SOCKET;
    unsigned short port_ = 0;
    std::thread acceptor_;
    net::Cancellation cancel_;
    bool winsock_ = false;
};

std::mutex g_lifecycle;
std::unique_ptr<Server> g_server;

// Safety net: the application should call Shutdown() itself.
struct ExitGuard {
    ~ExitGuard() { Shutdown(); }
} const g_exitGuard;

} // namespace

std::wstring Open(std::wstring_view url, std::wstring_view country, HRESULT* error) {
    HRESULT hr = S_OK;
    std::wstring address;
    do {
        if (!proxy::Enabled()) {
            hr = Win32Error(ERROR_ACCESS_DENIED);
            break;
        }
        std::wstring clean;
        if (hr = CleanTarget(url, clean); FAILED(hr)) break;
        if (proxy::Working(country).empty()) {
            hr = Win32Error(ERROR_NOT_FOUND);
            break;
        }
        std::lock_guard lock(g_lifecycle);
        if (!g_server) {
            auto server = std::make_unique<Server>();
            if (hr = server->Start(); FAILED(hr)) break;
            g_server = std::move(server);
        }
        const std::string token = g_server->NewSession(country);
        if (token.empty()) {
            hr = E_FAIL;
            break;
        }
        std::string narrow;
        for (const wchar_t c : clean) narrow += static_cast<char>(c);
        address = L"http://127.0.0.1:" + std::to_wstring(g_server->Port()) + L"/" + Widen(token) + L"/" + Widen(Base64UrlEncode(narrow)) + L"/" +
                  Widen(FileNameHint(clean));
    } while (false);
    if (error) *error = hr;
    return address;
}

void Shutdown() {
    std::lock_guard lock(g_lifecycle);
    if (!g_server) return;
    g_server->Stop();
    g_server.reset();
}

bool Running() {
    std::lock_guard lock(g_lifecycle);
    return g_server != nullptr;
}

unsigned short Port() {
    std::lock_guard lock(g_lifecycle);
    return g_server ? g_server->Port() : 0;
}

void SetTimeoutsForTests(DWORD firstByteMs, DWORD upstreamMs) {
    g_firstByteMs = firstByteMs ? firstByteMs : 10000;
    g_upstreamMs = upstreamMs ? upstreamMs : 6000;
}

bool Probe(std::wstring_view url, std::wstring_view country, ProbeResult& result) {
    result = ProbeResult{};
    if (!proxy::Enabled()) {
        result.error = Win32Error(ERROR_ACCESS_DENIED);
        return false;
    }
    std::wstring target;
    if (const HRESULT hr = CleanTarget(url, target); FAILED(hr)) {
        result.error = hr;
        return false;
    }
    net::Cancellation root; // never cancelled: each try has its own deadline
    const bool https = IsHttps(target);
    std::vector<std::wstring> excluded, doubtful;
    result.error = Win32Error(ERROR_NOT_FOUND);
    for (int attempt = 0; attempt < kProbeTries; ++attempt) {
        const auto chosen = Choose(country, https, excluded, {});
        if (!chosen) break;
        excluded.push_back(chosen->address);
        result.tries = attempt + 1;
        result.proxy = chosen->address;
        result.country = chosen->country;
        result.status = 0;
        result.error = Win32Error(ERROR_BAD_NET_RESP);
        FetchSpec spec;
        spec.url = target;
        spec.headers = L"Icy-MetaData: 1\r\n";
        spec.firstBytes = kProbeBytes;
        spec.relay = false;
        spec.parent = &root;
        Fetched up;
        const ULONGLONG started = GetTickCount64();
        const Outcome outcome = Fetch(chosen->address, spec, up);
        result.latencyMs = static_cast<DWORD>(GetTickCount64() - started);
        if (outcome == Outcome::Strong) {
            proxy::Report(chosen->address, false);
            continue;
        }
        if (outcome == Outcome::Weak) {
            doubtful.push_back(chosen->address);
            continue;
        }
        if (outcome == Outcome::Busy) {
            result.error = Win32Error(ERROR_BUSY);
            return false;
        }
        if (outcome != Outcome::Ready) {
            result.error = outcome == Outcome::Refused ? E_INVALIDARG : Win32Error(ERROR_CANCELLED);
            return false;
        }
        result.status = up.status;
        const std::string_view sample = std::string_view(up.first).substr(0, kProbeBytes);
        const bool success = up.status >= 200 && up.status < 300;
        ProbeResult::Kind kind = ProbeResult::Kind::None;
        if (success && up.judgement == Judgement::Playlist) {
            iptv::Manifest manifest;
            if (iptv::ReadManifest(net::Utf8ToWide(sample), up.finalUrl, manifest) && !manifest.drm) kind = ProbeResult::Kind::Hls;
        } else if (success && iptv::IsMediaSample(sample)) {
            kind = ProbeResult::Kind::Stream;
        } else if (success && !sample.empty() && HasIcyHeaders(up)) {
            kind = ProbeResult::Kind::Icy;
        }
        if (kind == ProbeResult::Kind::None) continue; // an answer, but not media: another exit may be treated differently
        result.media = true;
        result.kind = kind;
        result.error = S_OK;
        for (const std::wstring& address : doubtful) proxy::Report(address, false);
        proxy::Report(chosen->address, true);
        return true;
    }
    return false;
}

} // namespace maximus_studio::relay
