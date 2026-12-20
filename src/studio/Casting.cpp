// Implementation of Casting.h: UPnP/DLNA casting from the Player page. The pieces are: a small tolerant XML reader,
// SSDP discovery over UDP multicast, SOAP control of the renderer (SetAVTransportURI, Play, Stop) and a tiny HTTP
// file server that lets the renderer pull a local file from this PC. Discovery, SOAP and the server threads all run
// off the UI thread; nothing here touches windows.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include "Casting.h"

#include "MediaLinks.h"
#include "Network.h"
#include "UnicodeText.h"

#include <bcrypt.h>

#include <algorithm>
#include <cwctype>
#include <set>

namespace maximus_studio::cast {
namespace {

constexpr auto npos = std::wstring_view::npos;

std::wstring Lower(std::wstring_view text) {
    std::wstring out(text);
    for (auto& c : out) c = static_cast<wchar_t>(towlower(c));
    return out;
}

std::wstring Trim(std::wstring_view text) {
    while (!text.empty() && iswspace(text.front())) text.remove_prefix(1);
    while (!text.empty() && iswspace(text.back())) text.remove_suffix(1);
    return std::wstring(text);
}

// HTTP headers and SSDP are ASCII: any other character becomes a question mark.
std::string Ascii(std::wstring_view text) {
    std::string out;
    for (const wchar_t c : text) out += c < 128 ? static_cast<char>(c) : '?';
    return out;
}

// One AVTransport action on a renderer (instance 0, the only one a renderer normally has). The reply body is not needed.
HRESULT Soap(const Renderer& renderer, const wchar_t* action, const std::vector<std::pair<std::wstring, std::wstring>>& arguments,
             std::wstring& error) {
    std::wstring ignored;
    return SoapCall(renderer.control, kAvTransport, action, arguments, 64 * 1024, ignored, error);
}

// IPv4 addresses of the network adapters that are up, loopback excluded. GetAdaptersAddresses reports the size it
// needs when the buffer is too small, so the call is retried a few times in case the adapter list changes meanwhile.
std::vector<in_addr> LocalAddresses() {
    std::vector<in_addr> addresses;
    ULONG size = 16 * 1024;
    std::vector<BYTE> buffer;
    ULONG status = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && status == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(size);
        status = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr,
                                      reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    if (status != NO_ERROR) return addresses;
    for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
            if (unicast->Address.lpSockaddr->sa_family != AF_INET) continue;
            addresses.push_back(reinterpret_cast<sockaddr_in*>(unicast->Address.lpSockaddr)->sin_addr);
        }
    }
    return addresses;
}

// RAII for WSAStartup/WSACleanup; ok tells whether Winsock 2.2 could be started.
struct Winsock {
    bool ok = false;
    Winsock() {
        WSADATA data{};
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~Winsock() {
        if (ok) WSACleanup();
    }
};

// 128 random bits as 32 hex digits. It makes the served URL unguessable by other machines on the network.
std::string RandomToken() {
    BYTE bytes[16]{};
    BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    static constexpr char hex[] = "0123456789abcdef";
    std::string token;
    for (const BYTE b : bytes) {
        token += hex[b >> 4];
        token += hex[b & 15];
    }
    return token;
}

// send may take only part of the data, and a blocking call is capped at 1 MiB per attempt; false when the peer is gone.
bool SendAll(SOCKET socket, const char* data, size_t size) {
    while (size) {
        const int sent = send(socket, data, static_cast<int>(std::min<size_t>(size, 1 << 20)), 0);
        if (sent <= 0) return false;
        data += sent;
        size -= static_cast<size_t>(sent);
    }
    return true;
}

// ---- XML reading ----
// Past the comment, CDATA section, processing instruction or declaration that starts at `at`; `at` for anything else; npos
// if it never ends.
size_t SkipMarkup(std::wstring_view xml, size_t at) {
    const auto skip = [&](std::wstring_view open, std::wstring_view close) {
        const size_t end = xml.find(close, at + open.size());
        return end == npos ? npos : end + close.size();
    };
    if (xml.substr(at, 4) == L"<!--") return skip(L"<!--", L"-->");
    if (xml.substr(at, 9) == L"<![CDATA[") return skip(L"<![CDATA[", L"]]>");
    if (xml.substr(at, 2) == L"<?") return skip(L"<?", L"?>");
    if (xml.substr(at, 2) == L"<!") return skip(L"<!", L">");
    return at;
}

// The '>' that ends the tag whose name ends at `from`; a '>' in a quoted attribute value does not count. A quote that is
// never closed before the next '<' is not a value: the first '>' ends the tag then.
size_t TagEnd(std::wstring_view xml, size_t from) {
    wchar_t quote = 0;
    for (size_t i = from; i < xml.size(); ++i) {
        const wchar_t c = xml[i];
        if (quote) {
            if (c == quote) quote = 0;
            else if (c == L'<') break;
        } else if (c == L'"' || c == L'\'') {
            quote = c;
        } else if (c == L'>') {
            return i;
        }
    }
    return xml.find(L'>', from);
}

// Ignores the namespace prefix and the letter case: devices differ in how they write their descriptions.
bool SameName(std::wstring_view found, std::wstring_view name) {
    if (const size_t colon = found.find(L':'); colon != npos) found.remove_prefix(colon + 1);
    return found.size() == name.size() &&
           CompareStringOrdinal(found.data(), static_cast<int>(found.size()), name.data(), static_cast<int>(name.size()), TRUE) ==
               CSTR_EQUAL;
}

} // namespace

// Control characters other than tab and line breaks are not allowed in XML 1.0 and are replaced by a space.
std::wstring XmlEscape(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (const wchar_t c : text) {
        switch (c) {
        case L'&': out += L"&amp;"; break;
        case L'<': out += L"&lt;"; break;
        case L'>': out += L"&gt;"; break;
        case L'"': out += L"&quot;"; break;
        case L'\'': out += L"&apos;"; break;
        default: out += c < L' ' && c != L'\t' && c != L'\n' && c != L'\r' ? L' ' : c;
        }
    }
    return out;
}

std::wstring XmlUnescape(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    while (!text.empty()) {
        const size_t cdata = text.find(L"<![CDATA[");
        out += text::DecodeEntities(text.substr(0, cdata), false);
        if (cdata == npos) break;
        text.remove_prefix(cdata + 9);
        const size_t end = text.find(L"]]>");
        out += text.substr(0, end);
        if (end == npos) break;
        text.remove_prefix(end + 3);
    }
    return out;
}

bool NextXmlElement(std::wstring_view xml, size_t from, std::initializer_list<std::wstring_view> names, XmlElement& element) {
    for (size_t at = xml.find(L'<', from); at != npos;) {
        const size_t after = SkipMarkup(xml, at);
        if (after == npos) return false;
        if (after != at) {
            at = xml.find(L'<', after);
            continue;
        }
        const size_t nameStart = at + 1;
        const size_t nameEnd = xml.find_first_of(L" \t\r\n/>", nameStart);
        if (nameEnd == npos) return false;
        const std::wstring_view found = xml.substr(nameStart, nameEnd - nameStart);
        const auto wanted = std::find_if(names.begin(), names.end(), [&](std::wstring_view name) { return SameName(found, name); });
        if (wanted == names.end()) {
            at = xml.find(L'<', nameStart);
            continue;
        }
        const size_t tagEnd = TagEnd(xml, nameEnd);
        if (tagEnd == npos) return false;
        element.name = *wanted;
        element.tag = xml.substr(nameStart, tagEnd - nameStart);
        if (xml[tagEnd - 1] == L'/') {
            element.body = {};
            element.end = tagEnd + 1;
            return true;
        }
        // Look for the matching end tag. Elements of the same name nest, so depth counts the open ones; markup that
        // is not a tag (comments, CDATA) is skipped so that text inside it is never taken for a tag.
        size_t depth = 1;
        for (size_t cursor = tagEnd + 1;;) {
            const size_t open = xml.find(L'<', cursor);
            if (open == npos) return false;
            const size_t skipped = SkipMarkup(xml, open);
            if (skipped == npos) return false;
            if (skipped != open) {
                cursor = skipped;
                continue;
            }
            const bool closing = open + 1 < xml.size() && xml[open + 1] == L'/';
            const size_t innerStart = open + (closing ? 2 : 1);
            const size_t innerEnd = xml.find_first_of(L" \t\r\n/>", innerStart);
            if (innerEnd == npos) return false;
            const size_t end = TagEnd(xml, innerEnd);
            if (end == npos) return false;
            if (SameName(xml.substr(innerStart, innerEnd - innerStart), *wanted)) {
                if (closing) {
                    if (--depth == 0) {
                        element.body = xml.substr(tagEnd + 1, open - tagEnd - 1);
                        element.end = end + 1;
                        return true;
                    }
                } else if (xml[end - 1] != L'/') {
                    ++depth;
                }
            }
            cursor = end + 1;
        }
    }
    return false;
}

std::wstring XmlAttribute(std::wstring_view tag, std::wstring_view name) {
    size_t i = 0;
    const auto blanks = [&] {
        while (i < tag.size() && iswspace(tag[i])) ++i;
    };
    while (i < tag.size() && !iswspace(tag[i])) ++i; // element name
    for (;;) {
        blanks();
        const size_t start = i;
        while (i < tag.size() && tag[i] != L'=' && tag[i] != L'/' && !iswspace(tag[i])) ++i;
        const std::wstring_view found = tag.substr(start, i - start);
        blanks();
        if (i >= tag.size()) return {};
        if (tag[i] != L'=') {
            if (i == start) ++i; // a stray '/'
            continue;
        }
        ++i;
        blanks();
        std::wstring_view value;
        if (i < tag.size() && (tag[i] == L'"' || tag[i] == L'\'')) {
            const size_t end = tag.find(tag[i], i + 1);
            value = tag.substr(i + 1, end == npos ? npos : end - i - 1);
            i = end == npos ? tag.size() : end + 1;
        } else {
            const size_t end = tag.find_first_of(L" \t\r\n/", i);
            value = tag.substr(i, end == npos ? npos : end - i);
            i = end == npos ? tag.size() : end;
        }
        if (found == name) return XmlUnescape(value);
    }
}

std::wstring XmlText(std::wstring_view xml, std::wstring_view tag) {
    XmlElement element;
    return NextXmlElement(xml, 0, {tag}, element) ? Trim(XmlUnescape(element.body)) : std::wstring();
}

// The first AVTransport service gives the control URL. It may be relative: it is resolved against URLBase when the
// description has one, else against the address the description came from. True only with a usable control URL.
bool ParseDescription(std::wstring_view xml, std::wstring_view location, Renderer& renderer) {
    renderer = Renderer{};
    renderer.location = location;
    renderer.name = XmlText(xml, L"friendlyName");
    renderer.udn = XmlText(xml, L"UDN");
    std::wstring base = XmlText(xml, L"URLBase");
    if (base.empty()) base = location;
    XmlElement service;
    for (size_t from = 0; NextXmlElement(xml, from, {L"service"}, service); from = service.end) {
        if (XmlText(service.body, L"serviceType").find(L":service:AVTransport:") == std::wstring::npos) continue;
        const std::wstring control = XmlText(service.body, L"controlURL");
        if (control.empty()) continue;
        renderer.control = media::ResolveLink(base, control);
        break;
    }
    if (renderer.name.empty()) renderer.name = media::LinkHost(location);
    return media::IsWebLink(renderer.control);
}

std::wstring SsdpLocation(std::string_view response) {
    for (size_t start = 0; start < response.size();) {
        const size_t end = response.find('\n', start);
        std::string_view line = response.substr(start, (end == std::string_view::npos ? response.size() : end) - start);
        start = end == std::string_view::npos ? response.size() : end + 1;
        const size_t colon = line.find(':');
        // Only a header named location counts: its name is exactly 8 characters, followed at once by the colon.
        if (colon == std::string_view::npos || colon != 8) continue;
        if (_strnicmp(line.data(), "location", 8) != 0) continue;
        std::string_view value = line.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
        while (!value.empty() && (value.back() == '\r' || value.back() == ' ')) value.remove_suffix(1);
        std::wstring url = net::Utf8ToWide(value);
        return media::IsWebLink(url) ? url : std::wstring();
    }
    return {};
}

std::wstring MimeType(std::wstring_view link, bool video) {
    static constexpr std::pair<std::wstring_view, std::wstring_view> types[] = {
        {L"mp3", L"audio/mpeg"}, {L"mpa", L"audio/mpeg"}, {L"aac", L"audio/aac"}, {L"adts", L"audio/aac"}, {L"m4a", L"audio/mp4"},
        {L"flac", L"audio/flac"}, {L"wav", L"audio/wav"}, {L"ogg", L"audio/ogg"}, {L"oga", L"audio/ogg"}, {L"opus", L"audio/ogg"},
        {L"wma", L"audio/x-ms-wma"}, {L"ac3", L"audio/ac3"}, {L"ec3", L"audio/eac3"}, {L"amr", L"audio/amr"},
        {L"mka", L"audio/x-matroska"}, {L"weba", L"audio/webm"}, {L"alac", L"audio/mp4"}, {L"aiff", L"audio/aiff"},
        {L"aif", L"audio/aiff"}, {L"mp4", L"video/mp4"}, {L"mp4v", L"video/mp4"}, {L"m4v", L"video/mp4"},
        {L"mkv", L"video/x-matroska"}, {L"webm", L"video/webm"}, {L"avi", L"video/x-msvideo"}, {L"mov", L"video/quicktime"},
        {L"wmv", L"video/x-ms-wmv"}, {L"wm", L"video/x-ms-wm"}, {L"asf", L"video/x-ms-asf"}, {L"wtv", L"video/x-ms-wtv"},
        {L"dvr-ms", L"video/x-ms-dvr"}, {L"ts", L"video/mp2t"}, {L"m2ts", L"video/mp2t"}, {L"mts", L"video/mp2t"},
        {L"m2t", L"video/mp2t"}, {L"mpg", L"video/mpeg"}, {L"mpeg", L"video/mpeg"}, {L"vob", L"video/mpeg"},
        {L"3gp", L"video/3gpp"}, {L"3gpp", L"video/3gpp"}, {L"3g2", L"video/3gpp2"}, {L"3gp2", L"video/3gpp2"},
        {L"m3u8", L"application/vnd.apple.mpegurl"}};
    std::wstring_view path = link.substr(0, link.find_first_of(L"?#"));
    const size_t slash = path.find_last_of(L"/\\");
    const size_t dot = path.rfind(L'.');
    if (dot != npos && (slash == npos || dot > slash)) {
        const std::wstring ext = Lower(path.substr(dot + 1));
        for (const auto& [name, type] : types)
            if (ext == name) return std::wstring(type);
    }
    return video ? L"video/mp4" : L"audio/mpeg";
}

// DLNA.ORG_FLAGS 01700000... turns on the streaming and background transfer modes, connection stalling (the device
// may pause reading) and DLNA 1.5. DLNA.ORG_OP=01 announces byte-range support, so that the device can seek.
std::wstring Didl(std::wstring_view title, std::wstring_view url, std::wstring_view mime, bool live) {
    const bool video = mime.substr(0, 6) == L"video/";
    const wchar_t* type = video ? L"object.item.videoItem" : live ? L"object.item.audioItem.audioBroadcast" : L"object.item.audioItem.musicTrack";
    // File: byte-range seeking (DLNA.ORG_OP=01); live stream: no seeking.
    const std::wstring features = live ? L"*" : L"DLNA.ORG_OP=01;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000";
    return L"<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
           L"xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\"><item id=\"0\" parentID=\"-1\" restricted=\"1\"><dc:title>" +
           XmlEscape(title) + L"</dc:title><upnp:class>" + type + L"</upnp:class><res protocolInfo=\"http-get:*:" + XmlEscape(mime) +
           L":" + features + L"\">" + XmlEscape(url) + L"</res></item></DIDL-Lite>";
}

std::string SoapEnvelope(std::wstring_view action, const std::vector<std::pair<std::wstring, std::wstring>>& arguments,
                         std::wstring_view service) {
    std::wstring body = L"<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                        L"s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" +
                        std::wstring(action) + L" xmlns:u=\"" + std::wstring(service) + L"\">";
    for (const auto& [name, value] : arguments) body += L"<" + name + L">" + XmlEscape(value) + L"</" + name + L">";
    body += L"</u:" + std::wstring(action) + L"></s:Body></s:Envelope>\r\n";
    return net::WideToUtf8(body);
}

// first and last are inclusive byte offsets; last is clamped to the end of the file. False means the header is not
// understood or cannot be satisfied (the server then answers 416). Only the first range of a list is honored.
bool ParseRange(std::string_view value, uint64_t size, uint64_t& first, uint64_t& last) {
    while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
    if (size == 0 || value.size() < 7 || _strnicmp(value.data(), "bytes=", 6) != 0) return false;
    value.remove_prefix(6);
    value = value.substr(0, value.find(','));
    while (!value.empty() && (value.back() == ' ' || value.back() == '\r')) value.remove_suffix(1);
    const size_t dash = value.find('-');
    if (dash == std::string_view::npos) return false;
    // At most 19 digits, so the number always fits in 64 bits.
    const auto number = [](std::string_view text, uint64_t& out) {
        if (text.empty() || text.size() > 19) return false;
        out = 0;
        for (const char c : text) {
            if (c < '0' || c > '9') return false;
            out = out * 10 + static_cast<uint64_t>(c - '0');
        }
        return true;
    };
    uint64_t a = 0, b = 0;
    if (dash == 0) { // suffix range: the last n bytes
        if (!number(value.substr(1), b) || b == 0) return false;
        first = size - std::min(b, size);
        last = size - 1;
        return true;
    }
    if (!number(value.substr(0, dash), a) || a >= size) return false;
    if (dash + 1 == value.size()) b = size - 1;
    else if (!number(value.substr(dash + 1), b) || b < a) return false;
    first = a;
    last = std::min(b, size - 1);
    return true;
}

// ---- Network: SOAP, SSDP discovery and renderer control (blocking) ----
// direct = true keeps the request off the system proxy: renderers live on the local network. SOAPACTION is the quoted
// service type and action joined by a hash sign. On an HTTP error the UPnP fault code and description go to `error`.
HRESULT SoapCall(std::wstring_view control, std::wstring_view service, std::wstring_view action,
                 const std::vector<std::pair<std::wstring, std::wstring>>& arguments, size_t maxBytes, std::wstring& response,
                 std::wstring& error) {
    net::HttpRequest request;
    request.method = L"POST";
    request.url = std::wstring(control);
    request.direct = true;
    request.headers = L"Content-Type: text/xml; charset=\"utf-8\"\r\nSOAPACTION: \"" + std::wstring(service) + L"#" +
                      std::wstring(action) + L"\"\r\n";
    request.body = SoapEnvelope(action, arguments, service);
    request.maxBytes = maxBytes;
    net::HttpResult http;
    if (const HRESULT hr = net::HttpSend(request, http); FAILED(hr)) return hr;
    response = net::Utf8ToWide(http.body);
    if (http.status == 200) return S_OK;
    error = XmlText(response, L"errorDescription");
    const std::wstring code = XmlText(response, L"errorCode");
    if (error.empty()) error = L"HTTP " + std::to_wstring(http.status);
    if (!code.empty()) error += L" (" + code + L")";
    return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}

// SSDP M-SEARCH: one UDP socket per local address, bound to it and used as the multicast interface, so that every
// network card is searched (Wi-Fi and Ethernet, for instance). MX 2 asks devices to answer at random within 2 seconds
// and each request is sent twice because UDP may lose it. The wait is clamped to 0.5 .. 10 s and at most 32 distinct
// devices are collected.
std::vector<std::wstring> Search(std::wstring_view target, int waitMs, std::wstring& error) {
    std::vector<std::wstring> found;
    Winsock winsock;
    if (!winsock.ok) {
        error = L"Winsock";
        return found;
    }
    std::vector<in_addr> locals = LocalAddresses();
    if (locals.empty()) locals.push_back(in_addr{});
    const std::string search = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\nST: " +
                               Ascii(target) + "\r\nUSER-AGENT: Windows UPnP/1.1 MaximusAudio/4\r\n\r\n";
    sockaddr_in group{};
    group.sin_family = AF_INET;
    group.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &group.sin_addr);
    std::vector<SOCKET> sockets;
    for (const in_addr& local : locals) {
        const SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) continue;
        sockaddr_in bound{};
        bound.sin_family = AF_INET;
        bound.sin_addr = local;
        const DWORD ttl = 2;
        if (bind(s, reinterpret_cast<sockaddr*>(&bound), sizeof(bound)) != 0 ||
            setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&local), sizeof(local)) != 0) {
            closesocket(s);
            continue;
        }
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
        for (int repeat = 0; repeat < 2; ++repeat)
            sendto(s, search.data(), static_cast<int>(search.size()), 0, reinterpret_cast<sockaddr*>(&group), sizeof(group));
        sockets.push_back(s);
    }
    if (sockets.empty()) {
        error = L"SSDP";
        return found;
    }
    std::set<std::wstring> locations;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(std::clamp(waitMs, 500, 10000));
    for (ULONGLONG now = GetTickCount64(); now < deadline && locations.size() < 32; now = GetTickCount64()) {
        fd_set ready;
        FD_ZERO(&ready);
        for (const SOCKET s : sockets) FD_SET(s, &ready);
        const ULONGLONG remaining = deadline - now;
        timeval timeout{static_cast<long>(remaining / 1000), static_cast<long>(remaining % 1000 * 1000)};
        if (select(0, &ready, nullptr, nullptr, &timeout) <= 0) break;
        for (const SOCKET s : sockets) {
            if (!FD_ISSET(s, &ready)) continue;
            char buffer[2048];
            const int received = recv(s, buffer, sizeof(buffer) - 1, 0);
            if (received <= 0) continue;
            if (std::wstring location = SsdpLocation(std::string_view(buffer, static_cast<size_t>(received))); !location.empty())
                locations.insert(std::move(location));
        }
    }
    for (const SOCKET s : sockets) closesocket(s);
    found.assign(locations.begin(), locations.end());
    return found;
}

// One thread per device so that a device that never answers costs one timeout, not one per device. The reply size is
// capped at 512 KiB. The results arrive in any order.
std::vector<std::pair<std::wstring, std::wstring>> ReadDescriptions(const std::vector<std::wstring>& locations) {
    std::vector<std::pair<std::wstring, std::wstring>> descriptions;
    std::mutex lock;
    std::vector<std::thread> readers;
    for (const std::wstring& location : locations) {
        readers.emplace_back([&, location] {
            net::HttpRequest request;
            request.url = location;
            request.direct = true;
            request.maxBytes = 512 * 1024;
            net::HttpResult response;
            if (FAILED(net::HttpSend(request, response)) || response.status != 200) return;
            std::lock_guard guard(lock);
            descriptions.emplace_back(location, net::Utf8ToWide(response.body));
        });
    }
    for (auto& reader : readers) reader.join();
    return descriptions;
}

// A device may answer on several interfaces or addresses: renderers are de-duplicated by UDN (by control URL when it
// has none) and returned sorted by name, ignoring the letter case.
std::vector<Renderer> Discover(int waitMs, std::wstring& error) {
    std::vector<Renderer> renderers;
    for (const auto& [location, xml] : ReadDescriptions(Search(kMediaRenderer, waitMs, error))) {
        Renderer renderer;
        if (!ParseDescription(xml, location, renderer)) continue;
        const bool known = std::any_of(renderers.begin(), renderers.end(), [&](const Renderer& other) {
            return !renderer.udn.empty() ? other.udn == renderer.udn : other.control == renderer.control;
        });
        if (!known) renderers.push_back(std::move(renderer));
    }
    std::sort(renderers.begin(), renderers.end(), [](const Renderer& a, const Renderer& b) { return Lower(a.name) < Lower(b.name); });
    return renderers;
}

// Stop, then SetAVTransportURI with DIDL metadata (title and type shown on the device), then Play at speed 1.
HRESULT Play(const Renderer& renderer, std::wstring_view url, std::wstring_view title, std::wstring_view mime, bool live,
             std::wstring& error) {
    std::wstring ignored;
    Soap(renderer, L"Stop", {{L"InstanceID", L"0"}}, ignored); // some devices refuse a new item while playing
    if (const HRESULT hr = Soap(renderer, L"SetAVTransportURI",
                                {{L"InstanceID", L"0"}, {L"CurrentURI", std::wstring(url)}, {L"CurrentURIMetaData", Didl(title, url, mime, live)}},
                                error);
        FAILED(hr))
        return hr;
    return Soap(renderer, L"Play", {{L"InstanceID", L"0"}, {L"Speed", L"1"}}, error);
}

HRESULT Stop(const Renderer& renderer, std::wstring& error) { return Soap(renderer, L"Stop", {{L"InstanceID", L"0"}}, error); }

// ---- File server ----
// Starts listening on an ephemeral port of the interface that routes to the renderer. The URL path holds a random
// token followed by the file name, so only a device that was given the URL can fetch the file. Accept runs on its
// own thread until Close.
HRESULT FileServer::Serve(const std::filesystem::path& file, std::wstring_view peer, std::wstring& url) {
    Close();
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return E_FAIL;
    winsock_ = true;
    stop_ = false;

    // Local interface that reaches the device: a "connected" UDP socket sends nothing but selects the route.
    addrinfoW hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfoW* found = nullptr;
    if (GetAddrInfoW(std::wstring(peer).c_str(), L"1900", &hints, &found) != 0 || !found) {
        Close();
        return HRESULT_FROM_WIN32(WSAHOST_NOT_FOUND);
    }
    sockaddr_in local{};
    int length = sizeof(local);
    const SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const bool routed = probe != INVALID_SOCKET && connect(probe, found->ai_addr, static_cast<int>(found->ai_addrlen)) == 0 &&
                        getsockname(probe, reinterpret_cast<sockaddr*>(&local), &length) == 0;
    if (probe != INVALID_SOCKET) closesocket(probe);
    FreeAddrInfoW(found);
    if (!routed) {
        Close();
        return HRESULT_FROM_WIN32(WSAENETUNREACH);
    }

    const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    local.sin_port = 0;
    length = sizeof(local);
    if (listener == INVALID_SOCKET || bind(listener, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0 ||
        listen(listener, 8) != 0 || getsockname(listener, reinterpret_cast<sockaddr*>(&local), &length) != 0) {
        const HRESULT hr = HRESULT_FROM_WIN32(WSAGetLastError());
        if (listener != INVALID_SOCKET) closesocket(listener);
        Close();
        return FAILED(hr) ? hr : E_FAIL;
    }
    listener_ = listener;
    file_ = file;
    mime_ = Ascii(MimeType(file.wstring(), false));
    path_ = "/" + RandomToken() + "/" + net::WideToUtf8(net::UrlEncode(file.filename().wstring()));
    wchar_t address[INET_ADDRSTRLEN]{};
    InetNtopW(AF_INET, &local.sin_addr, address, ARRAYSIZE(address));
    url = L"http://" + std::wstring(address) + L":" + std::to_wstring(ntohs(local.sin_port)) + net::Utf8ToWide(path_);
    acceptor_ = std::thread([this] { Accept(); });
    return S_OK;
}

// Stops everything: the acceptor first, then the open connections are shut down so that blocked workers wake up and
// can be joined. Safe to call twice (the destructor does).
void FileServer::Close() {
    stop_ = true;
    if (acceptor_.joinable()) acceptor_.join();
    if (listener_ != ~uintptr_t{0}) {
        closesocket(static_cast<SOCKET>(listener_));
        listener_ = ~uintptr_t{0};
    }
    std::vector<std::thread> workers;
    {
        std::lock_guard guard(lock_);
        for (const uintptr_t client : clients_) shutdown(static_cast<SOCKET>(client), SD_BOTH);
        workers.swap(workers_);
    }
    for (auto& worker : workers) worker.join();
    if (winsock_) {
        WSACleanup();
        winsock_ = false;
    }
}

// Acceptor thread. select with a 250 ms timeout lets it notice stop_; it accepts at most 8 simultaneous connections
// (renderers open several while seeking) and gives each reader 15 s to send its request.
void FileServer::Accept() {
    const auto listener = static_cast<SOCKET>(listener_);
    while (!stop_) {
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(listener, &ready);
        timeval timeout{0, 250 * 1000};
        if (select(0, &ready, nullptr, nullptr, &timeout) <= 0) continue;
        const SOCKET client = accept(listener, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;
        std::lock_guard guard(lock_);
        // Finished threads are joined: a long playback with seeking opens many connections.
        for (auto it = workers_.begin(); it != workers_.end();) {
            if (WaitForSingleObject(it->native_handle(), 0) == WAIT_OBJECT_0) {
                it->join();
                it = workers_.erase(it);
            } else {
                ++it;
            }
        }
        if (clients_.size() >= 8 || stop_) {
            closesocket(client);
            continue;
        }
        const DWORD wait = 15000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait), sizeof(wait));
        clients_.push_back(client);
        workers_.emplace_back([this, client] { Answer(client); });
    }
}

// Worker of one connection. Reads the request head (at most 8 KiB), accepts only GET and HEAD for the secret path,
// honors one Range header (206, or 416 when it cannot be satisfied) and streams the file in 64 KiB chunks.
// The file is opened with full sharing so that the player may keep using it.
void FileServer::Answer(uintptr_t handle) {
    const auto client = static_cast<SOCKET>(handle);
    std::string request;
    char buffer[2048];
    while (request.find("\r\n\r\n") == std::string::npos && request.size() < 8192) {
        const int received = recv(client, buffer, sizeof(buffer), 0);
        if (received <= 0) break;
        request.append(buffer, static_cast<size_t>(received));
    }
    const auto reply = [&](const std::string& head) { SendAll(client, head.data(), head.size()); };
    const size_t lineEnd = request.find("\r\n");
    const std::string line = request.substr(0, lineEnd == std::string::npos ? 0 : lineEnd);
    const size_t space = line.find(' '), space2 = line.find(' ', space == std::string::npos ? 0 : space + 1);
    const std::string method = line.substr(0, space);
    std::string target = space == std::string::npos ? std::string() : line.substr(space + 1, space2 - space - 1);
    target = target.substr(0, target.find('?'));
    HANDLE file = INVALID_HANDLE_VALUE;
    LARGE_INTEGER size{};
    if (method != "GET" && method != "HEAD") {
        reply("HTTP/1.1 405 Method Not Allowed\r\nAllow: GET, HEAD\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else if (target != path_ ||
               (file = CreateFileW(file_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr)) == INVALID_HANDLE_VALUE ||
               !GetFileSizeEx(file, &size)) {
        reply("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else {
        const auto total = static_cast<uint64_t>(size.QuadPart);
        uint64_t first = 0, last = total ? total - 1 : 0;
        bool partial = false, invalid = false;
        for (size_t at = request.find("\r\n"); at != std::string::npos && at + 2 < request.size(); at = request.find("\r\n", at + 2)) {
            if (_strnicmp(request.c_str() + at + 2, "range:", 6) != 0) continue;
            const size_t end = request.find("\r\n", at + 2);
            partial = ParseRange(std::string_view(request).substr(at + 8, end - at - 8), total, first, last);
            invalid = !partial;
            break;
        }
        const std::string common = "Content-Type: " + mime_ +
                                   "\r\nAccept-Ranges: bytes\r\ntransferMode.dlna.org: Streaming\r\n"
                                   "contentFeatures.dlna.org: DLNA.ORG_OP=01;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000\r\n"
                                   "Connection: close\r\n";
        if (invalid) {
            reply("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */" + std::to_string(total) +
                  "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else {
            const uint64_t count = total ? last - first + 1 : 0;
            std::string head = partial ? "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + std::to_string(first) + "-" +
                                             std::to_string(last) + "/" + std::to_string(total) + "\r\n"
                                       : std::string("HTTP/1.1 200 OK\r\n");
            head += common + "Content-Length: " + std::to_string(count) + "\r\n\r\n";
            bool ok = SendAll(client, head.data(), head.size());
            LARGE_INTEGER offset{};
            offset.QuadPart = static_cast<LONGLONG>(first);
            if (method == "GET" && ok && SetFilePointerEx(file, offset, nullptr, FILE_BEGIN)) {
                std::vector<char> chunk(64 * 1024);
                for (uint64_t left = count; left && ok && !stop_;) {
                    DWORD read = 0;
                    if (!ReadFile(file, chunk.data(), static_cast<DWORD>(std::min<uint64_t>(left, chunk.size())), &read, nullptr) || !read)
                        break;
                    ok = SendAll(client, chunk.data(), read);
                    left -= read;
                }
            }
        }
    }
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    shutdown(client, SD_SEND);
    std::lock_guard guard(lock_);
    clients_.erase(std::remove(clients_.begin(), clients_.end(), handle), clients_.end());
    closesocket(client);
}

} // namespace maximus_studio::cast
