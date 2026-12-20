#pragma once
// Pure functions, except RadioBrowserServers. Web pages: YouTube, SoundCloud and Twitch play in their official embedded
// player (see OnlineServices.h); other sites open in the browser, where the sound still goes through Maximus.
#include "Network.h"

#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::media {

enum class LinkKind { Empty, File, Stream, Playlist, WebPage, Unsupported };

// Strips spaces and quotes; adds https:// to a bare domain name ("www.example.com/radio"; "song.mp3" is a file, not a
// domain). Spaces and accents of a web address become %XX, an international host name punycode.
std::wstring NormalizeLink(std::wstring_view text);
LinkKind ClassifyLink(std::wstring_view link); // normalized link
bool IsWebLink(std::wstring_view link);        // complete http(s) URL, no credentials
std::wstring LocalPath(std::wstring_view link); // absolute Windows path or explicit file://; empty otherwise
bool IsWebVideoPage(std::wstring_view url);    // video or music site played by the browser
std::wstring LinkHost(std::wstring_view url);  // lowercase host name, no port or credentials
std::wstring LinkTitle(std::wstring_view link); // last path segment without extension (fallback title)

struct Entry {
    std::wstring title, url;
    std::wstring group; // IPTV M3U: group-title or #EXTGRP (channel category)
    std::wstring logo;
};
struct Playlist {
    std::vector<Entry> entries;
    bool hls = false; // HLS list (#EXT-X-...): the stream plays directly, without splitting it
    size_t rejected = 0; // unusable entries (judged without contacting the channels)
};
inline constexpr size_t kPlaylistEntries = 500;  // ordinary playlists
inline constexpr size_t kChannelEntries = 20000; // IPTV channel lists
// M3U/M3U8 (plain, IPTV, HLS; "url|headers" of Kodi lists), PLS, ASX/WAX/WVX, XSPF, JSPF, WPL/ZPL/SMIL, B4S (Winamp),
// CUE and MPCPL, with LF, CRLF or CR line ends (see formats::PlaylistExtensions).
// `base`: address or path of the list, for relative links; at most `limit` entries.
Playlist ParsePlaylist(std::wstring_view text, std::wstring_view base, size_t limit = kPlaylistEntries);
std::wstring ResolveLink(std::wstring_view base, std::wstring_view link);
// M3U8 (UTF-8): #EXTM3U, then #EXTINF:-1[ group-title="..."],title and the link of each entry.
std::wstring WritePlaylist(const std::vector<Entry>& entries);

struct Station {
    std::wstring name, url, uuid, tags, country, codec;
    int bitrate = 0; // kbit/s, 0 if unknown
};
std::vector<Station> ParseStations(const net::JsonValue& json, size_t limit = 100);
std::wstring StationLabel(const Station& station);

// Radio Browser search path: optional `key`=`value` filter (e.g. tag=rock or language=french), free text in the name,
// most listened stations first, dead links excluded.
std::wstring StationsPath(std::wstring_view key, std::wstring_view value, std::wstring_view search, int limit);
// Radio Browser servers (DNS SRV record _api._tcp.radio-browser.info in random order, then the known servers).
std::vector<std::wstring> RadioBrowserServers();

std::wstring FormatTime(double seconds); // m:ss or h:mm:ss; "" if the duration is unknown or infinite

} // namespace maximus_studio::media
