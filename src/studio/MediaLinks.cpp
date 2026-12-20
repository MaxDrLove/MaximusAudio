#include <winsock2.h>
#include <ws2tcpip.h>
#include "MediaLinks.h"

#include "MediaFormats.h"
#include "Subtitles.h"
#include "UnicodeText.h"

#include <windns.h>
#include <shlwapi.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <set>

namespace maximus_studio::media {
namespace {

constexpr auto npos = std::wstring_view::npos;

bool IsSpace(wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == L'\f' || c == L'\v' || c == 0xA0 || c == 0xFEFF;
}

std::wstring_view Trim(std::wstring_view text) {
    while (!text.empty() && IsSpace(text.front())) text.remove_prefix(1);
    while (!text.empty() && IsSpace(text.back())) text.remove_suffix(1);
    return text;
}

// ASCII-only lowercase: the length is unchanged, so positions found also hold for the original text.
std::wstring AsciiLower(std::wstring_view text) {
    std::wstring lower(text);
    for (auto& c : lower) if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
    return lower;
}

bool StartsWith(std::wstring_view text, std::wstring_view prefix) { return text.substr(0, prefix.size()) == prefix; }

std::wstring Scheme(std::wstring_view link) {
    const size_t colon = link.find(L"://");
    if (colon == npos || colon == 0) return {};
    for (const wchar_t c : link.substr(0, colon))
        if (!(c < 128 && (iswalnum(c) || c == L'+' || c == L'-' || c == L'.'))) return {};
    return AsciiLower(link.substr(0, colon));
}

bool Digit(wchar_t c) { return c >= L'0' && c <= L'9'; }
bool Letter(wchar_t c) { return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z'); }
bool Hex(wchar_t c) { return Digit(c) || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F'); }

bool UrlCharacters(std::wstring_view url) {
    for (size_t i = 0; i < url.size(); ++i) {
        const wchar_t c = url[i];
        if (c <= L' ' || (c >= 0x7f && c <= 0x9f) || IsSpace(c) || iswspace(c) ||
            std::wstring_view(L"\\\"<>|^`{}").find(c) != npos) return false;
        if (c == L'%') {
            if (i + 2 >= url.size() || !Hex(url[i + 1]) || !Hex(url[i + 2])) return false;
            if (url[i + 1] == L'0' || url[i + 1] == L'1' ||
                (url[i + 1] == L'7' && (url[i + 2] == L'f' || url[i + 2] == L'F'))) return false;
            i += 2;
        }
    }
    return true;
}

bool DiskPath(std::wstring_view path) {
    return path.size() >= 3 && Letter(path[0]) && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/');
}

bool IsLocalPath(std::wstring_view path) {
    const bool disk = DiskPath(path);
    if (!disk) {
        if (!StartsWith(path, L"\\\\")) return false;
        const size_t share = path.find_first_of(L"\\/", 2);
        if (share == npos || share == 2 || share + 1 >= path.size() || path.substr(2, share - 2) == L"." ||
            path[share + 1] == L'\\' || path[share + 1] == L'/') return false;
        const auto name = AsciiLower(path.substr(share + 1, path.find_first_of(L"\\/", share + 1) - (share + 1)));
        if (name == L"pipe" || name == L"mailslot") return false;
    }
    if (path.find_first_of(L"<>:\"|?*", disk ? 2 : 0) != npos ||
        std::any_of(path.begin(), path.end(), [](wchar_t c) { return c < L' ' || c == 0x7f; })) return false;
    const auto filename = path.substr(path.find_last_of(L"\\/") + 1);
    const auto device = AsciiLower(Trim(filename.substr(0, filename.find(L'.'))));
    return device != L"con" && device != L"prn" && device != L"aux" && device != L"nul" && device != L"conin$" &&
           device != L"conout$" && !(device.size() == 4 && (device.starts_with(L"com") || device.starts_with(L"lpt")) &&
                                     (Digit(device.back()) || device.back() == L'¹' || device.back() == L'²' || device.back() == L'³'));
}

// One single reading of the URL authority for WinHTTP, Media Foundation, WebView2 and the browser.
std::wstring_view NetworkHost(std::wstring_view url) {
    const size_t start = url.find(L"://");
    if (start == npos || !UrlCharacters(url)) return {};
    auto authority = url.substr(start + 3);
    authority = authority.substr(0, authority.find_first_of(L"/?#"));
    if (authority.empty() || authority.find(L'@') != npos) return {};
    const bool ipv6 = authority.front() == L'[';
    const size_t end = ipv6 ? authority.find(L']') : authority.find(L':');
    if (ipv6 && end == npos) return {};
    auto host = authority.substr(0, ipv6 ? end + 1 : end);
    const auto suffix = authority.substr(host.size());
    if (!suffix.empty()) {
        if (suffix.front() != L':' || suffix.size() == 1 || suffix.size() > 6) return {};
        unsigned port = 0;
        for (const wchar_t c : suffix.substr(1)) {
            if (!Digit(c)) return {};
            port = port * 10 + c - L'0';
        }
        if (!port || port > 65535) return {};
    }
    if (ipv6) {
        IN6_ADDR address{};
        if (InetPtonW(AF_INET6, std::wstring(host.substr(1, host.size() - 2)).c_str(), &address) != 1) return {};
    } else {
        if (host.ends_with(L'.')) host.remove_suffix(1);
        if (host.empty() || host.size() > 253 || host.ends_with(L'.')) return {};
        for (size_t pos = 0; pos < host.size();) {
            const size_t dot = host.find(L'.', pos);
            const auto label = host.substr(pos, dot == npos ? npos : dot - pos);
            if (label.empty() || label.size() > 63 || label.front() == L'-' || label.back() == L'-' ||
                !std::all_of(label.begin(), label.end(), [](wchar_t c) { return Letter(c) || Digit(c) || c == L'-'; })) return {};
            if (dot == npos) break;
            pos = dot + 1;
        }
        if (std::all_of(host.begin(), host.end(), [](wchar_t c) { return Digit(c) || c == L'.'; })) {
            IN_ADDR address{};
            if (InetPtonW(AF_INET, std::wstring(host).c_str(), &address) != 1) return {};
        }
    }
    return host;
}

std::wstring Extension(std::wstring_view link) {
    if (!Scheme(link).empty()) {
        const size_t host = link.find(L"://") + 3;
        link = link.substr(0, link.find_first_of(L"?#", host));
        const size_t path = link.find(L'/', host);
        if (path == npos) return {};
        link = link.substr(path);
    }
    const size_t slash = link.find_last_of(L"/\\");
    const std::wstring_view name = slash == npos ? link : link.substr(slash + 1);
    const size_t dot = name.rfind(L'.');
    return dot == npos ? std::wstring() : AsciiLower(name.substr(dot + 1));
}

bool IsPlaylistExtension(const std::wstring& ext) {
    const auto& lists = formats::PlaylistExtensions();
    return std::find(lists.begin(), lists.end(), ext) != lists.end();
}

// A name that ends like a file ("song.mp3", "list.m3u8", "film.srt") is a file name, not a domain name; "mov" is both
// a video format and a real domain extension.
bool IsFileExtension(const std::wstring& ext) {
    const auto& media = formats::MediaExtensions();
    return ext != L"mov" && (IsPlaylistExtension(ext) || std::find(media.begin(), media.end(), ext) != media.end() ||
                             subtitles::IsSubtitleFile(L"x." + ext));
}

bool IsHttpScheme(std::wstring_view link) {
    const std::wstring scheme = Scheme(link);
    return scheme == L"http" || scheme == L"https";
}

// Spaces, accents and other non-ASCII characters of an address, which pasted links and playlists carry although a URL
// cannot, become %XX (UTF-8); an international host name becomes punycode. `absolute`: the text starts with "scheme://".
std::wstring EncodeUrl(std::wstring_view url, bool absolute) {
    if (std::none_of(url.begin(), url.end(), [](wchar_t c) { return c == L' ' || c > 0x7E; })) return std::wstring(url);
    std::wstring out;
    size_t rest = 0;
    if (absolute) {
        const size_t start = url.find(L"://") + 3;
        rest = std::min(url.find_first_of(L"/?#", start), url.size());
        const std::wstring_view authority = url.substr(start, rest - start);
        const size_t hostEnd = authority.empty() ? npos : authority.front() == L'[' ? authority.find(L']') : authority.find(L':');
        const std::wstring_view host = authority.substr(0, hostEnd == npos ? npos : hostEnd);
        out.assign(url.substr(0, start));
        std::wstring ascii(host);
        if (authority.find(L'@') == npos && std::any_of(host.begin(), host.end(), [](wchar_t c) { return c > 0x7E; })) {
            const std::wstring unicode(host);
            const int size = IdnToAscii(0, unicode.c_str(), static_cast<int>(unicode.size()), nullptr, 0);
            std::wstring converted(static_cast<size_t>(std::max(size, 0)), L'\0');
            if (size > 0 && IdnToAscii(0, unicode.c_str(), static_cast<int>(unicode.size()), converted.data(), size) == size) ascii = converted;
        }
        out += ascii;
        out.append(authority.substr(host.size()));
    }
    static constexpr wchar_t hex[] = L"0123456789ABCDEF";
    for (const unsigned char byte : net::WideToUtf8(url.substr(rest))) {
        if (byte != ' ' && byte < 0x80) out += static_cast<wchar_t>(byte);
        else out += {L'%', hex[byte >> 4], hex[byte & 15]};
    }
    return out;
}

std::wstring PercentDecode(std::wstring_view text) {
    const std::string bytes = net::WideToUtf8(text);
    std::string out;
    const auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == '%' && i + 2 < bytes.size() && hex(bytes[i + 1]) >= 0 && hex(bytes[i + 2]) >= 0) {
            out += static_cast<char>(hex(bytes[i + 1]) * 16 + hex(bytes[i + 2]));
            i += 2;
        } else out += bytes[i];
    }
    return net::Utf8ToWide(out);
}

std::wstring XmlDecode(std::wstring_view text) {
    text = Trim(text);
    if (StartsWith(text, L"<![CDATA[")) {
        text.remove_prefix(9);
        return std::wstring(Trim(text.substr(0, text.find(L"]]>"))));
    }
    return text::DecodeEntities(text, false);
}

size_t FindTag(std::wstring_view lower, std::wstring_view name, size_t from) {
    const std::wstring open = L"<" + std::wstring(name);
    for (size_t at = lower.find(open, from); at != npos; at = lower.find(open, at + 1)) {
        const size_t next = at + open.size();
        if (next < lower.size() && (lower[next] == L'>' || lower[next] == L'/' || IsSpace(lower[next]))) return at;
    }
    return npos;
}

std::wstring ElementText(std::wstring_view text, std::wstring_view lower, std::wstring_view name) {
    const size_t at = FindTag(lower, name, 0);
    if (at == npos) return {};
    const size_t open = lower.find(L'>', at);
    if (open == npos || lower[open - 1] == L'/') return {};
    const size_t close = lower.find(L"</" + std::wstring(name), open);
    return XmlDecode(text.substr(open + 1, (close == npos ? text.size() : close) - open - 1));
}

std::wstring Attribute(std::wstring_view tag, std::wstring_view lowerTag, std::wstring_view name) {
    for (size_t at = lowerTag.find(name); at != npos; at = lowerTag.find(name, at + 1)) {
        if (at == 0 || !IsSpace(lowerTag[at - 1])) continue;
        size_t i = at + name.size();
        while (i < tag.size() && IsSpace(tag[i])) ++i;
        if (i >= tag.size() || tag[i] != L'=') continue;
        ++i;
        while (i < tag.size() && IsSpace(tag[i])) ++i;
        if (i >= tag.size()) return {};
        if (tag[i] == L'"' || tag[i] == L'\'') {
            const size_t end = tag.find(tag[i], i + 1);
            return XmlDecode(tag.substr(i + 1, (end == npos ? tag.size() : end) - i - 1));
        }
        const size_t end = tag.find_first_of(L" \t\r\n/>", i);
        return XmlDecode(tag.substr(i, (end == npos ? tag.size() : end) - i));
    }
    return {};
}

template <typename Visit>
void ForEachBlock(std::wstring_view text, std::wstring_view lower, std::wstring_view name, Visit&& visit) {
    const std::wstring close = L"</" + std::wstring(name);
    for (size_t at = FindTag(lower, name, 0); at != npos;) {
        const size_t end = lower.find(close, at);
        const size_t stop = end == npos ? text.size() : end;
        visit(text.substr(at, stop - at), lower.substr(at, stop - at));
        at = end == npos ? npos : FindTag(lower, name, end);
    }
}

template <typename Add>
void AsxRefs(std::wstring_view block, std::wstring_view lower, const std::wstring& title, Add&& add) {
    for (size_t at = FindTag(lower, L"ref", 0); at != npos; at = FindTag(lower, L"ref", at + 1)) {
        const size_t end = lower.find(L'>', at);
        const size_t stop = end == npos ? block.size() : end;
        add(title, Attribute(block.substr(at, stop - at), lower.substr(at, stop - at), L"href"));
    }
}

std::wstring Clean(std::wstring_view text) {
    std::wstring out(Trim(text));
    for (auto& c : out) if (c < L' ') c = L' ';
    return out;
}

// Elements <media|audio|video|ref src="..."> of WPL (Windows Media Player), ZPL (Zune) and SMIL lists, in document order.
// One pass: each '<' and '>' is looked up once, whatever the input.
template <typename Add>
void SmilMedia(std::wstring_view text, std::wstring_view lower, Add&& add) {
    size_t close = 0;
    for (size_t at = lower.find(L'<'); at != npos;) {
        if (lower.compare(at, 4, L"<!--") == 0) {
            const size_t end = lower.find(L"-->", at + 4);
            if (end == npos) return;
            at = lower.find(L'<', end + 3);
            continue;
        }
        const size_t next = lower.find(L'<', at + 1);
        if (close != npos && close <= at) close = lower.find(L'>', at);
        const size_t stop = std::min({close, next, text.size()});
        const std::wstring_view tag = text.substr(at, stop - at), lowerTag = lower.substr(at, stop - at);
        const std::wstring_view name = lowerTag.substr(1, lowerTag.find_first_of(L" \t\r\n/>", 1) - 1);
        if (name == L"media" || name == L"audio" || name == L"video" || name == L"ref") {
            std::wstring title = Attribute(tag, lowerTag, L"tracktitle");
            if (title.empty()) title = Attribute(tag, lowerTag, L"title");
            if (title.empty()) title = Attribute(tag, lowerTag, L"alt");
            if (const std::wstring artist = Attribute(tag, lowerTag, L"trackartist"); !artist.empty() && !title.empty())
                title = artist + L" - " + title;
            add(title, Attribute(tag, lowerTag, L"src"));
        }
        at = next;
    }
}

// Winamp (B4S) writes a local file as "file:C:\Music\a.mp3", which is not a URL.
std::wstring WinampPath(std::wstring_view playstring) {
    playstring = Trim(playstring);
    if (AsciiLower(playstring.substr(0, 5)) == L"file:") {
        auto path = playstring.substr(5);
        if (StartsWith(path, L"//") && DiskPath(path.substr(2))) path.remove_prefix(2);
        if (DiskPath(path) || StartsWith(path, L"\\\\")) return std::wstring(path);
    }
    return std::wstring(playstring);
}

// Lines split at LF, CRLF or the CR alone of old Mac files.
template <typename Visit>
void ForEachLine(std::wstring_view text, Visit&& visit) {
    for (size_t start = 0; start < text.size();) {
        const size_t end = text.find_first_of(L"\r\n", start);
        visit(Trim(text.substr(start, (end == npos ? text.size() : end) - start)));
        if (end == npos) break;
        start = end + 1;
        if (text[end] == L'\r' && start < text.size() && text[start] == L'\n') ++start;
    }
}

// Next word of a CUE line: "between quotes" or up to the next space.
std::wstring CueWord(std::wstring_view& line) {
    line = Trim(line);
    std::wstring word;
    if (line.empty()) return word;
    if (line.front() == L'"') {
        const size_t close = line.find(L'"', 1);
        word.assign(line.substr(1, (close == npos ? line.size() : close) - 1));
        line = close == npos ? std::wstring_view() : line.substr(close + 1);
    } else {
        const size_t end = line.find_first_of(L" \t");
        word.assign(line.substr(0, end));
        line = end == npos ? std::wstring_view() : line.substr(end);
    }
    return word;
}

struct CueFile {
    std::wstring name, title, performer;
    int tracks = 0;
};

// CUE sheet: FILE "album.flac" WAVE, TRACK 01 AUDIO, TITLE and PERFORMER. One entry per audio file (the player does not
// seek to the INDEX points); disc images (BINARY, MOTOROLA) are left out. Nothing if the text is not a CUE sheet.
std::optional<std::vector<Entry>> CueEntries(std::wstring_view text) {
    std::vector<CueFile> files;
    std::wstring albumTitle, albumPerformer;
    bool sheet = false;
    ForEachLine(text, [&](std::wstring_view line) {
        const std::wstring command = AsciiLower(CueWord(line));
        if (command == L"file") {
            CueFile file;
            file.name = CueWord(line);
            const std::wstring type = AsciiLower(CueWord(line));
            if (type == L"binary" || type == L"motorola") file.name.clear(); // disc image: its tracks must not describe the previous file
            if (!file.name.empty() || !type.empty()) files.push_back(std::move(file));
        } else if (command == L"track" && !files.empty()) {
            const std::wstring number = CueWord(line);
            if (!number.empty() && std::all_of(number.begin(), number.end(), Digit) && !CueWord(line).empty()) {
                ++files.back().tracks;
                sheet = true;
            }
        } else if (command == L"title" || command == L"performer") {
            std::wstring value = Clean(CueWord(line));
            const bool album = files.empty() || files.back().tracks == 0;
            std::wstring& target = command == L"title" ? (album ? albumTitle : files.back().title) : (album ? albumPerformer : files.back().performer);
            if (target.empty()) target = std::move(value);
        }
    });
    std::vector<Entry> entries;
    if (!sheet) return std::nullopt;
    const bool image = files.size() == 1; // one file for the whole album
    for (const CueFile& file : files) {
        if (file.name.empty()) continue;
        // A single file holds the whole album, which names it; otherwise the file is one track.
        std::wstring title = image && !albumTitle.empty() ? albumTitle : !file.title.empty() ? file.title : albumTitle;
        const std::wstring& performer = image && !albumPerformer.empty() ? albumPerformer : !file.performer.empty() ? file.performer : albumPerformer;
        if (!performer.empty()) title = title.empty() ? performer : performer + L" - " + title;
        Entry entry;
        entry.title = std::move(title);
        entry.url = file.name;
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::wstring ExtinfAttribute(std::wstring_view header, std::wstring_view key) {
    const std::wstring lower = AsciiLower(header);
    const std::wstring wanted = AsciiLower(key) + L"=";
    for (size_t at = lower.find(wanted); at != npos; at = lower.find(wanted, at + 1)) {
        if (at > 0 && !IsSpace(lower[at - 1])) continue;
        const size_t value = at + wanted.size();
        if (value >= header.size()) break;
        const wchar_t quote = header[value];
        if (quote == L'"' || quote == L'\'') {
            const size_t close = header.find(quote, value + 1);
            return Clean(header.substr(value + 1, (close == npos ? header.size() : close) - value - 1));
        }
        const size_t end = header.find_first_of(L" \t", value);
        return Clean(header.substr(value, (end == npos ? header.size() : end) - value));
    }
    return {};
}

// Splits '-1 tvg-name="A, B" group-title="X",Title' into header and title: a comma inside quotes is not the separator.
std::pair<std::wstring_view, std::wstring_view> SplitExtinf(std::wstring_view info) {
    wchar_t quote = 0;
    for (size_t i = 0; i < info.size(); ++i) {
        const wchar_t c = info[i];
        if (quote) {
            if (c == quote) quote = 0;
        } else if (c == L'"') {
            quote = c;
        } else if (c == L',') {
            return {info.substr(0, i), info.substr(i + 1)};
        }
    }
    return {info, {}};
}

std::wstring M3uText(std::wstring_view text) {
    std::wstring out = Clean(text);
    for (auto& c : out) if (c == L'"') c = L'\'';
    return out;
}
} // namespace

std::wstring NormalizeLink(std::wstring_view text) {
    text = Trim(text);
    while (text.size() >= 2 && ((text.front() == L'"' && text.back() == L'"') || (text.front() == L'\'' && text.back() == L'\'') ||
                                (text.front() == L'<' && text.back() == L'>')))
        text = Trim(text.substr(1, text.size() - 2));
    std::wstring link(text);
    if (link.empty() || IsLocalPath(link)) return link;
    if (!Scheme(link).empty()) return IsHttpScheme(link) ? EncodeUrl(link, true) : link;
    // A bare domain name (www.example.com, example.org/radio) gets https://; with a port (Shoutcast or Icecast
    // radio server, example.com:8000/live) it gets http://. A file name ("song.mp3", "list.m3u") is not a domain name.
    std::wstring_view host = std::wstring_view(link).substr(0, link.find_first_of(L"/?#"));
    const size_t colon = host.find(L':');
    const std::wstring_view port = colon == npos ? std::wstring_view() : host.substr(colon + 1);
    if (colon != npos && (port.empty() || port.size() > 5 || !std::all_of(port.begin(), port.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; })))
        return link;
    host = host.substr(0, colon);
    bool domain = host.size() > 3 && host.find(L'.') != npos && host.find_first_of(L" \t\\") == npos && host.front() != L'.' &&
                  host.back() != L'.';
    if (domain && IsFileExtension(AsciiLower(host.substr(host.rfind(L'.') + 1)))) domain = false;
    return domain ? EncodeUrl((colon == npos ? L"https://" : L"http://") + link, true) : link;
}

bool IsWebLink(std::wstring_view link) {
    const std::wstring scheme = Scheme(link);
    return (scheme == L"http" || scheme == L"https") && !NetworkHost(link).empty();
}

std::wstring LinkHost(std::wstring_view url) {
    return Scheme(url).empty() ? std::wstring() : AsciiLower(NetworkHost(url));
}

std::wstring LocalPath(std::wstring_view link) {
    if (IsLocalPath(link)) return std::wstring(link);
    if (Scheme(link) != L"file" || !UrlCharacters(link) || link.find_first_of(L"?#") != npos ||
        link.size() > 32767) return {};
    const auto rest = link.substr(7);
    if (rest.starts_with(L'/')) {
        if (!DiskPath(rest.substr(1))) return {};
    } else {
        const auto slash = rest.find(L'/');
        if (slash == npos || NetworkHost(L"http://" + std::wstring(rest.substr(0, slash))) != rest.substr(0, slash)) return {};
    }
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (FAILED(PathCreateFromUrlW(std::wstring(link).c_str(), path.data(), &size, 0))) return {};
    path.resize(size);
    return IsLocalPath(path) ? path : std::wstring();
}

bool IsWebVideoPage(std::wstring_view url) {
    static constexpr std::wstring_view sites[] = {
        L"youtube.com", L"youtu.be", L"youtube-nocookie.com", L"vimeo.com", L"dailymotion.com", L"dai.ly", L"twitch.tv",
        L"tiktok.com", L"facebook.com", L"fb.watch", L"instagram.com", L"x.com", L"twitter.com", L"soundcloud.com",
        L"bandcamp.com", L"mixcloud.com", L"spotify.com", L"deezer.com", L"music.apple.com", L"tidal.com", L"qobuz.com",
        L"music.amazon.com", L"pandora.com", L"audiomack.com", L"bilibili.com", L"nicovideo.jp", L"rumble.com", L"kick.com",
        L"odysee.com", L"vk.com", L"ok.ru", L"tunein.com", L"radio.garden", L"iheart.com"};
    if (!IsWebLink(url)) return false;
    const std::wstring host = LinkHost(url);
    return std::any_of(std::begin(sites), std::end(sites), [&](std::wstring_view site) {
        return host == site || (host.size() > site.size() && host.compare(host.size() - site.size(), site.size(), site) == 0 &&
                                host[host.size() - site.size() - 1] == L'.');
    });
}

LinkKind ClassifyLink(std::wstring_view link) {
    if (Trim(link).empty()) return LinkKind::Empty;
    const std::wstring scheme = Scheme(link);
    if (scheme == L"http" || scheme == L"https") {
        if (!IsWebLink(link)) return LinkKind::Unsupported;
        if (IsWebVideoPage(link)) return LinkKind::WebPage;
        return IsPlaylistExtension(Extension(link)) ? LinkKind::Playlist : LinkKind::Stream;
    }
    if (const auto path = LocalPath(link); !path.empty())
        return IsPlaylistExtension(Extension(path)) ? LinkKind::Playlist : LinkKind::File;
    if ((scheme == L"rtsp" || scheme == L"rtsps" || scheme == L"mms") && !NetworkHost(link).empty()) return LinkKind::Stream;
    return LinkKind::Unsupported;
}

std::wstring LinkTitle(std::wstring_view link) {
    link = Trim(link);
    const bool web = !Scheme(link).empty();
    if (web) link = link.substr(0, link.find_first_of(L"?#", link.find(L"://") + 3));
    while (!link.empty() && (link.back() == L'/' || link.back() == L'\\')) link.remove_suffix(1);
    const size_t slash = link.find_last_of(L"/\\");
    std::wstring name(slash == npos ? link : link.substr(slash + 1));
    if (web) {
        if (slash != npos && slash >= 2 && link.substr(slash - 2, 3) == L"://") return LinkHost(link); // address without a path
        name = PercentDecode(name);
    }
    if (const size_t dot = name.rfind(L'.'); dot != npos && dot > 0 && name.size() - dot <= 6) name.erase(dot);
    return Clean(name);
}

std::wstring ResolveLink(std::wstring_view base, std::wstring_view link) {
    link = Trim(link);
    if (link.empty() || link.front() == L'#') return {};
    const bool remote = IsWebLink(base);
    if (DiskPath(link) || StartsWith(link, L"\\\\") || Scheme(link) == L"file")
        return remote ? std::wstring() : LocalPath(link);
    if (!Scheme(link).empty()) {
        const std::wstring encoded = IsHttpScheme(link) ? EncodeUrl(link, true) : std::wstring(link);
        return ClassifyLink(encoded) == LinkKind::Unsupported ? std::wstring() : encoded;
    }
    // A malformed or non-hierarchical scheme (file:, data:, C:relative...) is not a relative path.
    if (link.substr(0, link.find_first_of(L"/\\?#")).find(L':') != npos) return {};
    if (remote) {
        const std::wstring encodedLink = EncodeUrl(link, false); // "My Song é.mp3" next to a web playlist
        link = encodedLink;
        if (!UrlCharacters(link)) return {};
        if (StartsWith(link, L"//")) {
            std::wstring url = Scheme(base) + L":" + std::wstring(link);
            return IsWebLink(url) ? url : std::wstring();
        }
        const auto path = base.substr(0, base.find_first_of(L"?#"));
        if (link.front() == L'?') return std::wstring(path) + std::wstring(link);
        const size_t host = path.find(L"://") + 3;
        const auto origin = path.substr(0, path.find(L'/', host));
        const auto suffix = link.find_first_of(L"?#");
        std::wstring joined;
        if (link.front() != L'/') {
            const auto directory = path.substr(origin.size());
            joined = directory.empty() ? L"/" : std::wstring(directory.substr(0, directory.rfind(L'/') + 1));
        }
        joined.append(link.substr(0, suffix));
        std::vector<std::wstring_view> segments;
        const std::wstring_view full(joined);
        for (size_t pos = 1;;) {
            const size_t slash = full.find(L'/', pos);
            const auto segment = full.substr(pos, slash == npos ? npos : slash - pos);
            if (segment == L"..") { if (!segments.empty()) segments.pop_back(); }
            else if (segment != L".") segments.push_back(segment);
            if (slash == npos) {
                if (segment == L"." || segment == L"..") segments.emplace_back();
                break;
            }
            pos = slash + 1;
        }
        std::wstring url(origin);
        for (const auto segment : segments) { url += L'/'; url.append(segment); }
        if (suffix != npos) url.append(link.substr(suffix));
        return url;
    }
    const std::wstring path = LocalPath(base);
    if (path.empty()) return {};
    auto combined = (std::filesystem::path(path).parent_path() / std::filesystem::path(link)).lexically_normal();
    return LocalPath(combined.make_preferred().native());
}

Playlist ParsePlaylist(std::wstring_view text, std::wstring_view base, size_t limit) {
    Playlist list;
    text = Trim(text);
    if (text.empty() || (!base.empty() && !IsWebLink(base) && LocalPath(base).empty()) ||
        std::any_of(text.begin(), text.end(), [](wchar_t c) { return c < L' ' && c != L'\t' && c != L'\r' && c != L'\n'; }))
        return list;
    const std::wstring lower = AsciiLower(text);
    const auto add = [&](const std::wstring& title, std::wstring_view url, Entry extra = {}) {
        if (list.entries.size() >= limit) return;
        url = Trim(url);
        // Kodi and VLC lists append request headers to a web link: "http://host/live.m3u8|User-Agent=x&Referer=y".
        if (const size_t bar = url.find(L'|'); bar != npos && IsHttpScheme(url.substr(0, bar))) url = Trim(url.substr(0, bar));
        const std::wstring resolved = ResolveLink(base, url);
        if (resolved.empty()) { ++list.rejected; return; }
        extra.title = Clean(title);
        extra.url = resolved;
        list.entries.push_back(std::move(extra));
    };
    const auto lines = [&](auto&& visit) { ForEachLine(text, visit); };

    if (StartsWith(lower, L"[playlist]")) { // PLS: FileN=, TitleN=
        std::map<int, Entry> items;
        lines([&](std::wstring_view line) {
            const size_t equal = line.find(L'=');
            if (equal == npos) return;
            const std::wstring key = AsciiLower(Trim(line.substr(0, equal)));
            const std::wstring_view value = Trim(line.substr(equal + 1));
            for (const auto& [prefix, field] : {std::pair{L"file", &Entry::url}, std::pair{L"title", &Entry::title}}) {
                const std::wstring_view name(prefix);
                if (key.size() <= name.size() || !StartsWith(key, name)) continue;
                const std::wstring digits = key.substr(name.size());
                if (!std::all_of(digits.begin(), digits.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; }) || digits.size() > 6) continue;
                items[std::stoi(digits)].*field = value;
            }
        });
        for (const auto& [index, entry] : items) if (!entry.url.empty()) add(entry.title, entry.url);
        return list;
    }
    if (FindTag(lower, L"asx", 0) != npos) { // ASX: <entry><title/><ref href=""/></entry>
        ForEachBlock(text, lower, L"entry", [&](std::wstring_view block, std::wstring_view blockLower) {
            AsxRefs(block, blockLower, ElementText(block, blockLower, L"title"), add);
        });
        if (FindTag(lower, L"entry", 0) == npos) AsxRefs(text, lower, std::wstring(), add);
        return list;
    }
    if (FindTag(lower, L"playlist", 0) != npos && FindTag(lower, L"track", 0) != npos) { // XSPF: <track><location/>
        ForEachBlock(text, lower, L"track", [&](std::wstring_view block, std::wstring_view blockLower) {
            add(ElementText(block, blockLower, L"title"), ElementText(block, blockLower, L"location"));
        });
        return list;
    }
    if (FindTag(lower, L"smil", 0) != npos) { // WPL, ZPL, SMIL: <media src=""/>
        SmilMedia(text, lower, add);
        return list;
    }
    if (FindTag(lower, L"playlist", 0) != npos && FindTag(lower, L"entry", 0) != npos) { // B4S (Winamp): <entry Playstring="">
        ForEachBlock(text, lower, L"entry", [&](std::wstring_view block, std::wstring_view blockLower) {
            add(ElementText(block, blockLower, L"name"), WinampPath(Attribute(block, blockLower, L"playstring")));
        });
        return list;
    }
    if (text.front() == L'{') { // JSPF (XSPF in JSON): {"playlist":{"track":[{"location":["http://..."],"title":""}]}}
        net::JsonValue json;
        if (!net::ParseJson(net::WideToUtf8(text), json, true)) return list;
        const net::JsonValue* playlist = json.Find(L"playlist");
        const net::JsonValue* tracks = playlist ? playlist->Find(L"track") : nullptr;
        if (!tracks || tracks->kind != net::JsonValue::Kind::Array) return list;
        for (const net::JsonValue& track : tracks->items) {
            const net::JsonValue* location = track.Find(L"location");
            if (location && location->kind == net::JsonValue::Kind::Array && !location->items.empty()) location = &location->items.front();
            if (location && location->kind == net::JsonValue::Kind::String) add(track.String(L"title"), location->text);
        }
        return list;
    }
    if (text.front() == L'<' || text.front() == L'[') return list; // HTML, unknown XML
    if (StartsWith(lower, L"mpcplaylist")) { // Media Player Classic: "N,filename,path"
        lines([&](std::wstring_view line) {
            const size_t first = line.find(L','), second = first == npos ? npos : line.find(L',', first + 1);
            if (second != npos && AsciiLower(Trim(line.substr(first + 1, second - first - 1))) == L"filename") add(std::wstring(), line.substr(second + 1));
        });
        return list;
    }
    const std::wstring_view first = Trim(std::wstring_view(lower).substr(0, lower.find_first_of(L"\r\n")));
    const bool extended = StartsWith(first, L"#extm3u") && (first.size() == 7 || first[7] == L' ' || first[7] == L'\t'); // IPTV lists add attributes
    bool hls = false;
    lines([&](std::wstring_view line) { if (AsciiLower(line.substr(0, 7)) == L"#ext-x-") hls = true; });
    if (hls) {
        // The engine opens the whole manifest: never hand it a partially invalid list.
        bool target = false;
        const auto inspect = [&](std::wstring_view uri, bool playable) {
            if (ResolveLink(base, uri).empty()) ++list.rejected;
            else if (playable) target = true;
        };
        lines([&](std::wstring_view line) {
            if (line.empty()) return;
            if (line.front() != L'#') { inspect(line, true); return; }
            if (AsciiLower(line.substr(0, 7)) != L"#ext-x-") return;
            const auto tag = AsciiLower(line);
            for (size_t pos = tag.find(L"uri="); pos != npos; pos = tag.find(L"uri=", pos)) {
                pos += 4;
                if (pos == tag.size() || tag[pos] != L'"') { ++list.rejected; break; }
                const size_t end = tag.find(L'"', ++pos);
                if (end == npos) { ++list.rejected; break; }
                const bool playable = tag.starts_with(L"#ext-x-i-frame-stream-inf:") || tag.starts_with(L"#ext-x-media:") ||
                                      tag.starts_with(L"#ext-x-part:");
                inspect(line.substr(pos, end - pos), playable);
                pos = end + 1;
            }
        });
        list.hls = extended && target && !list.rejected;
        return list;
    }
    if (!extended) {
        if (const auto cue = CueEntries(text)) { // CUE sheet: FILE "album.flac" WAVE
            for (const Entry& entry : *cue) add(entry.title, entry.url);
            return list;
        }
    }
    // M3U: #EXTINF:duration[ IPTV attributes],title, optional #EXTGRP:group, then the link.
    Entry pending;
    std::wstring title, group;
    lines([&](std::wstring_view line) {
        if (line.empty() || list.entries.size() >= limit) return;
        if (line.front() == L'#') {
            const std::wstring head = AsciiLower(line.substr(0, 8));
            if (StartsWith(head, L"#extinf:")) {
                const auto [header, name] = SplitExtinf(line.substr(8));
                pending = Entry{};
                pending.group = ExtinfAttribute(header, L"group-title");
                pending.logo = ExtinfAttribute(header, L"tvg-logo");
                title = Clean(name);
                if (title.empty()) title = ExtinfAttribute(header, L"tvg-name");
            } else if (StartsWith(head, L"#extgrp:")) {
                group = Clean(line.substr(8));
            }
            return;
        }
        if (pending.group.empty()) pending.group = group;
        // An "Unauthorized" reply (even with HTTP 200) is not a one-channel list.
        if (!extended && title.empty() && line.find_first_of(L"/\\.") == npos) ++list.rejected;
        else add(title, line, std::move(pending));
        pending = Entry{};
        title.clear();
        group.clear();
    });
    return list;
}

std::wstring WritePlaylist(const std::vector<Entry>& entries) {
    std::wstring text = L"#EXTM3U\r\n";
    for (const Entry& entry : entries) {
        const auto kind = ClassifyLink(entry.url);
        if (kind == LinkKind::Empty || kind == LinkKind::Unsupported) continue;
        text += L"#EXTINF:-1";
        if (!entry.logo.empty()) text += L" tvg-logo=\"" + M3uText(entry.logo) + L"\"";
        if (!entry.group.empty()) text += L" group-title=\"" + M3uText(entry.group) + L"\"";
        text += L"," + Clean(entry.title) + L"\r\n" + entry.url + L"\r\n";
    }
    return text;
}

std::vector<Station> ParseStations(const net::JsonValue& json, size_t limit) {
    std::vector<Station> stations;
    if (json.kind != net::JsonValue::Kind::Array) return stations;
    std::set<std::wstring> seen;
    for (const auto& item : json.items) {
        if (stations.size() >= limit) break;
        if (item.kind != net::JsonValue::Kind::Object) continue;
        if (const auto* ok = item.Find(L"lastcheckok"); ok &&
            !(ok->kind == net::JsonValue::Kind::Number && ok->number == 1) &&
            !(ok->kind == net::JsonValue::Kind::Bool && ok->boolean) &&
            !(ok->kind == net::JsonValue::Kind::String && ok->text == L"1")) continue;
        Station station;
        station.url = Trim(item.String(L"url_resolved"));
        if (!IsWebLink(station.url)) station.url = Trim(item.String(L"url"));
        if (!IsWebLink(station.url) || !seen.insert(station.url).second) continue;
        station.name = Clean(item.String(L"name"));
        if (station.name.empty()) station.name = LinkHost(station.url);
        station.uuid = Clean(item.String(L"stationuuid"));
        station.tags = Clean(item.String(L"tags"));
        station.country = Clean(item.String(L"countrycode"));
        station.codec = Clean(item.String(L"codec"));
        if (_wcsicmp(station.codec.c_str(), L"unknown") == 0) station.codec.clear();
        const double bitrate = item.Number(L"bitrate");
        station.bitrate = std::isfinite(bitrate) ? static_cast<int>(std::clamp(bitrate, 0.0, 100000.0)) : 0;
        stations.push_back(std::move(station));
    }
    return stations;
}

std::wstring StationLabel(const Station& station) {
    std::wstring label = station.name;
    if (!station.country.empty()) label += L" \u00B7 " + station.country;
    if (!station.codec.empty()) {
        label += L" \u00B7 " + station.codec;
        if (station.bitrate > 0) label += L" " + std::to_wstring(station.bitrate) + L" kbit/s";
    }
    return label;
}

std::wstring StationsPath(std::wstring_view key, std::wstring_view value, std::wstring_view search, int limit) {
    std::wstring path = L"/json/stations/search?";
    if (!key.empty() && !Trim(value).empty()) path += std::wstring(key) + L"=" + net::UrlEncode(Trim(value)) + L"&";
    if (!Trim(search).empty()) path += L"name=" + net::UrlEncode(Trim(search)) + L"&";
    return path + L"order=clickcount&reverse=true&hidebroken=true&limit=" + std::to_wstring(std::clamp(limit, 1, 500));
}

std::vector<std::wstring> RadioBrowserServers() {
    std::vector<std::wstring> servers;
    DNS_RECORDW* records = nullptr;
    if (DnsQuery_W(L"_api._tcp.radio-browser.info", DNS_TYPE_SRV, DNS_QUERY_STANDARD, nullptr, reinterpret_cast<PDNS_RECORD*>(&records),
                   nullptr) == ERROR_SUCCESS) {
        for (const DNS_RECORDW* record = records; record; record = record->pNext) {
            if (record->wType != DNS_TYPE_SRV || !record->Data.SRV.pNameTarget) continue;
            std::wstring host = AsciiLower(record->Data.SRV.pNameTarget);
            while (!host.empty() && host.back() == L'.') host.pop_back();
            constexpr std::wstring_view domain = L".radio-browser.info";
            if (host.size() > domain.size() && host.compare(host.size() - domain.size(), domain.size(), domain) == 0 &&
                std::find(servers.begin(), servers.end(), host) == servers.end())
                servers.push_back(host);
        }
        DnsRecordListFree(reinterpret_cast<PDNS_RECORD>(records), DnsFreeRecordList);
    }
    std::shuffle(servers.begin(), servers.end(), std::mt19937(std::random_device{}())); // spreads the load across servers
    for (const wchar_t* known : {L"de1.api.radio-browser.info", L"nl1.api.radio-browser.info", L"at1.api.radio-browser.info"})
        if (std::find(servers.begin(), servers.end(), known) == servers.end()) servers.emplace_back(known);
    return servers;
}

std::wstring FormatTime(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0 || seconds > 1e9) return {};
    const long long total = static_cast<long long>(seconds);
    wchar_t text[32]{};
    if (total >= 3600) swprintf_s(text, L"%lld:%02lld:%02lld", total / 3600, total / 60 % 60, total % 60);
    else swprintf_s(text, L"%lld:%02lld", total / 60, total % 60);
    return text;
}

} // namespace maximus_studio::media
