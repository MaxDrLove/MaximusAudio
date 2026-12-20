# Licenses, third-party services and commercial compliance

This document explains how Maximus Audio implements media playback and online services, which terms of use apply and which decisions follow from them. It is the basis for the legal review before a sale or a publication on the Microsoft Store.

> This document is not legal advice. Service terms change: re-read the official texts cited at each release and have the commercial distribution validated by a lawyer.

Terms re-read on the day of version 1.0.0 (official sources of each service):

| Service | Reference text |
|---|---|
| YouTube | [YouTube API Services Terms of Service](https://developers.google.com/youtube/terms/api-services-terms-of-service), [Developer Policies](https://developers.google.com/youtube/terms/developer-policies), [Required Minimum Functionality](https://developers.google.com/youtube/terms/required-minimum-functionality) |
| SoundCloud | [API Terms of Use](https://developers.soundcloud.com/docs/api/terms-of-use), Help Center (commercial use) |
| Twitch | [Developer Agreement](https://www.twitch.tv/p/legal/developer-agreement/), [Embedding Twitch](https://dev.twitch.tv/docs/embed/) |
| Radio Browser | [radio-browser.info](https://www.radio-browser.info), [API documentation](https://api.radio-browser.info) |
| Free-TV | [Free-TV/IPTV](https://github.com/Free-TV/IPTV): public M3U lists of free channels (the repository has no license file, so nothing is bundled) |
| iptv-org | [iptv-org/iptv](https://github.com/iptv-org/iptv): public M3U lists of free channels by country and language (The Unlicense, public domain); read only by **Update list**, nothing is bundled |
| LRCLIB | [lrclib.net](https://lrclib.net) |
| Apple Podcasts | [iTunes Search API](https://developer.apple.com/library/archive/documentation/AudioVideo/Conceptual/iTuneSearchAPI/) (directory lookup only; episodes remain on publishers' servers) |
| Audius | [Audius API](https://docs.audius.org/) (`app_name` identifies the client) |
| Internet Archive | [Terms of Use](https://www.archive.org/about/terms.php); rights and reuse terms vary by item |
| WebView2 | License of the `Microsoft.Web.WebView2` SDK (BSD), reproduced in `THIRD-PARTY-NOTICES.txt` |

## 1. Principle adopted

1. **No extraction from embedded players.** YouTube, SoundCloud and Twitch use official players in WebView2. Download is for direct files the user is authorized to save; conversion uses local files and Windows codecs. Neither an accessible URL nor a successful transfer establishes redistribution rights.
2. **No publisher key is shipped.** YouTube, SoundCloud and Twitch searches use the user's own keys, protected with DPAPI. Only the classic version offers **Search without an API key** (enabled by default). The sites' own endpoints (§ 2 bis) **do not comply with the services' terms**.
3. **No content is bundled**: no TV channel, no IPTV list, no lyrics. The Player downloads the public Free-TV lists only when the user opens them, and the iptv-org lists only when the user updates a list (§ 8); the user opens their own links, files and lists.
4. **No decoder is shipped.** Formats are played by Windows Media Foundation and by Microsoft's official extensions. No GPL code and no patent license are therefore needed.
5. **Nothing is sent over the network without a user action, except the automatic lyrics search.** Running a search, opening a link, choosing a radio station, opening or updating an IPTV list, opening the Network source, requesting lyrics or a cast: every connection results from a user action. Automatic lyrics search is enabled by default and can be disabled in the Karaoke page.

## 2. Requested features and decisions

| Requested feature | Implementation | Applicable terms | Decision |
|---|---|---|---|
| YouTube search and viewing | YouTube Data API v3 (`search`, `videoEmbeddable=true&videoSyndicated=true`) with the user's key; without a key, the site's InnerTube endpoint (§ 2 bis); official IFrame player | Developer Policies, Required Minimum Functionality; YouTube Terms of Service (without a key) | Shipped, without a publisher key; **keyless search not compliant** |
| Caching YouTube videos | — | Prohibited (see § 3) | **Refused** |
| SoundCloud search and listening | `api.soundcloud.com/tracks` API (the user's OAuth "client credentials"); without a key, `api-v2.soundcloud.com` with the site's client ID (§ 2 bis); official widget | API Terms of Use; SoundCloud Terms of Use (without a key) | Shipped; commercial agreement to be obtained (see § 5); **keyless search not compliant** |
| Caching SoundCloud music | — | Prohibited (see § 3) | **Refused** |
| TV and IPTV channels | Free-TV lists fetched from GitHub on request (copy kept for offline use), merged on request with the iptv-org lists after a test of every stream, and M3U/M3U8 lists provided by the user, played by Media Foundation | Broadcasters' rights; the Free-TV repository states no license; iptv-org: The Unlicense | Shipped, **no list bundled** |
| Radio | Radio Browser community directory (popular, genres, decades, French-language, regions) or direct link | Free use of the directory; stations' rights | Shipped |
| Radio recording | User-initiated copy of a direct station stream to the local Music folder; no extraction from embedded players | Directory access does not grant recording or redistribution rights. Check the broadcaster's terms and applicable law | Only for authorized recordings |
| Twitch videos, channels and clips | Helix API (the user's token); without a key, `gql.twitch.tv` with the site's client ID (§ 2 bis); official `player.twitch.tv` and `clips.twitch.tv/embed` players | Developer Agreement, embedding rules; Twitch Terms of Service (without a key) | Shipped; **keyless search not compliant** |
| Playlists and queue | Queue of at most 1000 items, saved as M3U8; m3u, m3u8, pls, asx, xspf lists | — | Shipped |
| Subtitles | SRT and WebVTT files, chosen or found next to the video | — | Shipped (not the tracks embedded in MKV files) |
| External storage | USB drives, disks, cards: 6 folder levels, at most 5000 files | — | Shipped (no audio CD) |
| Local disks | The **This computer** source lists the music and video files of the user's folders and of the fixed disks (names, sizes and attributes only, at most 30,000 files); nothing is sent, copied or cached | — | Shipped |
| Network media | DLNA/UPnP media servers (SSDP discovery, ContentDirectory `Browse` and `Search`), mapped drives and Windows shared folders (SMB, read by Windows with the user's credentials) on the local network, played by Media Foundation | Rights of the media owners | Shipped; local network only, nothing copied or cached |
| Casting to a device | DLNA/UPnP on the local network; Miracast through Windows | — | Shipped for files and streams; **not** for online players |
| Formats MP4, MKV, AVI, FLAC, MOV, WMV, MP3, AAC, OGG, WEBM... | Media Foundation and Microsoft Store extensions | Microsoft licenses granted to the user | Shipped, formats report in Settings |
| 4K UHD, HDR | Hardware decoding (Media Foundation DXGI manager) | — | 4K depending on the decoders; HDR not verified (see § 7) |
| Karaoke lyrics | LRCLIB (artist, title, album, duration) | Lyrics publishers' rights | Shipped; a license must be arranged before sale (see § 6) |
| Podcast search | Apple iTunes Search API directory; episode playback at the publisher's link | Apple's API requirements; publisher and episode rights | Directory search only; no episode hosting or content bundled |
| Audius search and playback | Audius open API (`app_name`); public track stream | Audius API terms and artists' rights | Shipped; content is not downloaded or cached |
| Internet Archive search and playback | Archive advanced search and metadata; only supported audio/video files are offered | Rights differ by item and collection | Shipped; users must respect each item's rights statement |
| Transparent main window | Opacity from 30 to 100% | Players: no overlaid element | Shipped; window opaque while an embedded video is shown |

## 2 bis. Search without an API key

So that search can fill the Player list without a key, `online::Search` (`src\studio\OnlineServices.cpp`) queries, when no key is saved, the internal interfaces that the sites use for their own pages:

| Service | Request | Identifier |
|---|---|---|
| YouTube | `POST https://www.youtube.com/youtubei/v1/search` (`WEB` client, "Videos" filter) | None |
| SoundCloud | `GET https://api-v2.soundcloud.com/search/tracks` | Public `client_id` read from the `soundcloud.com` scripts |
| Twitch | `POST https://gql.twitch.tv/gql` (`searchFor`, then the channel's clips or videos) | Public `Client-Id` read from the `www.twitch.tv` page |

The identifiers are read on the first search, kept in memory only, and read again once if the service rejects them. Only titles, authors, durations and links are kept, as with keys; playback always goes through the official players. The browser no longer opens automatically, only with the **Website** button.

**Limitations to be aware of:**

- These interfaces are **not documented**: they can change or be blocked without notice. Search then shows an error, and search with keys remains available.
- They are **not permitted** for a third-party application. The terms of use of YouTube, SoundCloud and Twitch essentially restrict automated access to their published APIs and to their application IDs, and the terms of their APIs require a registered application. With this mode, the application therefore no longer complies with the principle of § 1.
- Without the official API's `videoEmbeddable` filter, a YouTube video whose author forbids embedding can appear in the results; the official player then shows its error.
- Publishing on the **Microsoft Store** or **selling** with this mode enabled risks a certification refusal, a removal or a claim from the services: see the checklist in § 11.

The option can be turned off in **Settings > Player > Search without an API key** (`HKCU\Software\MaximusAudio\Studio`, value `PlaybackOptions`, bit 2). This disables the website-based fallbacks for YouTube, SoundCloud and Twitch and prompts for a key. It does not disable Podcasts, Audius or Internet Archive: these separate public catalogs use documented APIs that do not require a key. Selecting Audius can request its public trending list.

Twitch's keyless GraphQL search can be rejected by the site's integrity check. Maximus Audio does not attempt to evade that check; use a Twitch API key in Settings instead.

The Deezer API, iTunes preview clips and Openverse were considered but not added: they either lack an appropriate supported playback/API route for this player or do not provide the requested full-track playback. The Podcasts catalog uses Apple's directory API, not iTunes preview audio.

## 3. Why media caching is refused

The request was about "caching" YouTube videos and SoundCloud music. The terms of these services expressly forbid it:

- **YouTube, Developer Policies**: it is forbidden to "*download, import, backup, cache, or store copies of YouTube audiovisual content without YouTube's prior written approval*" and to "*make content available for offline playback*". It is also forbidden to "*separate, isolate, or modify the audio or video components*" of YouTube content.
- **SoundCloud, API Terms of Use**: an application "*must not include file-save functionality, or otherwise [be] designed to cache, download or persistently store any User Content*". Only a temporary cache, for the duration of the session, is tolerated.
- **Twitch**: embedded playback must go through the official players (`player.twitch.tv`, `clips.twitch.tv/embed`), with the required `parent` parameter.

As a result:

- the player pages are served with `Cache-Control: no-store` from a local virtual origin;
- only the **search results** (titles, links, thumbnails) are kept **in memory**, at most 50 searches for 30 minutes, then erased when the application closes;
- the WebView2 HTTP cache (folder `%LOCALAPPDATA%\MaximusAudio\WebView2`) is managed by the browser engine, as in Edge, and is never read by Maximus Audio;
- the interface text reminds users of this: "Official player; search with or without a key (Settings). Nothing is downloaded or recorded."

Caching would only be possible with YouTube's **written approval** or a **contract** with SoundCloud.

## 4. Requirements of the embedded players

| Requirement | Source | Implementation |
|---|---|---|
| Viewport of at least 200 × 200 px (480 × 270 recommended at 16:9) | YouTube, Required Minimum Functionality | The Player panel (about 364 × 216 DIP) is sufficient; the video window does not go below this minimum |
| Viewport of at least 400 × 300 px | Twitch, Embedding Twitch | The panel is too small: Twitch videos open in the separate video window, which cannot shrink below 400 × 300 |
| Autoplay only if the player is visible | YouTube, Twitch | When another page is displayed, the video moves to a 16:9 overlay window (480 × 270; 534 × 300 for Twitch) in the corner of the screen, and goes back to the panel when the user returns to the Player. If the window cannot open, the video is paused |
| Closing the viewport stops the video | YouTube, Twitch | Closing the video window pauses playback, with a message, if the panel cannot host it |
| No element overlaid on the player | YouTube | The main window becomes opaque again while an embedded video is displayed; the studio's subtitles do not apply to online players |
| Service controls, ads and notices kept | All | The official players are used as they are; DevTools, context menus and host objects are disabled; external links open in the browser |
| `parent` parameter | Twitch | The page passes `parent=location.hostname`, i.e. the virtual origin `kEmbedHost` |

These rules are coded in `online::MinimumViewport`, `online::FitsPanel` and `online::CompactViewport` (`src\studio\OnlineServices.cpp`) and checked by `maximus_studio_test --media`. The UI test measures the real Player panel.

SoundCloud audio has no viewport requirement: it keeps playing when the user switches page, like a radio. Minimizing the main window does not pause videos, like a minimized browser.

**To do before publication**: the virtual origin `maximus-audio.example` (`kEmbedHost`, `src\studio\OnlineServices.h`) is a reserved demonstration name. Replace it with a subdomain of the publisher's domain (for example `player.<your-domain>`). It does not need to serve any pages, because WebView2 handles it locally. Then declare it in the consoles of the services that require it.

## 5. Commercial use: agreements to obtain

| Service | Situation | Action before sale |
|---|---|---|
| **SoundCloud** | The Help Center states: "*Generally, our public APIs cannot be used for commercial use cases*". | Obtain an agreement from SoundCloud, or disable SoundCloud search in the paid version (the official player remains usable with a link). |
| **YouTube** | Commercial use is possible within the API terms: do not sell access to the content, do not modify the player or hide its ads. Daily quota per Google Cloud project (one search costs 100 units). | Each user provides their own key and quota. A quota increase goes through YouTube's compliance audit. |
| **Twitch** | Embedding is allowed under the rules of the Developer Agreement and of the embedded players. | Keep the official players, their controls and their ads. |
| **Radio Browser** | Free community directory. Each listen calls `/json/url/<uuid>`, which counts a click for the station, as the project requests. | Optional: support the project. Broadcasting rights rest with the stations. |
| **LRCLIB** | Free community database; the lyrics rights belong to the publishers. | See § 6. |

The names and trademarks YouTube, SoundCloud, Twitch and Radio Browser belong to their owners. Maximus Audio is not affiliated with, endorsed by or sponsored by them (notice present in `THIRD-PARTY-NOTICES.txt`). Do not use their logos in the Store listing without permission.

## 6. Karaoke lyrics

- The lyrics come from **LRCLIB** (`lrclib.net/api/`). The service only receives the artist, title, album and duration of the track. The lyrics are kept in memory (32 tracks) and are never saved to disk.
- Automatic search is **enabled by default**; the user can disable it in the Karaoke page. While it is enabled, the studio also asks the web radio being played for its current title (ICY metadata, one request every 15 seconds to the station's own server) and sends only the resulting artist and title to LRCLIB.
- Lyrics are copyright-protected works. LRCLIB is a community database that grants no license. For a **commercial version**, arrange a license with an authorized provider (LyricFind, Musixmatch...), or replace the search with opening the user's `.lrc` files. Opening these files is not available yet, but the LRC format is already parsed by `src\studio\Lyrics.cpp`.
- Karaoke displays the text; it does not isolate or modify the voice of YouTube content.

## 7. Formats, codecs, UHD and HDR

- **No decoder is shipped**: no FFmpeg, no libVLC, no GPL code, no codec subject to patents. Playback goes through Windows Media Foundation (`IMFMediaEngine`).
- Windows 11 natively plays most common formats. The formats report (Settings) lists the decoders actually present on the computer and the playable file types. The Player recognizes 31 extensions, plus m3u, m3u8, pls, asx and xspf playlists.
- Other codecs come from **Microsoft's official extensions**, which the user installs from the Store (the "Microsoft Store extensions" button in Settings). Microsoft licenses them to the user:

| Extension | Store ID |
|---|---|
| HEVC Video Extensions (H.265, often used for 4K and HDR) | `9NMZLZ57R3T7` |
| VP9 Video Extensions | `9N4D0MSMP0PT` |
| AV1 Video Extension | `9MVZQVXJBQ9V` |
| MPEG-2 Video Extension | `9N95Q1ZZPMH4` |
| Web Media Extensions (Ogg, Vorbis, Opus, WebM) | `9N5TDP8VCMHS` |

- **4K/UHD**: hardware decoding through the Media Foundation DXGI manager when the graphics card allows it. The formats report (Settings) lists the decoders present and the displays.
- **HDR**: the formats report shows whether HDR is enabled on each display (ST.2084 color space). Rendering goes through the Media Foundation presentation in windowed mode (`MF_MEDIA_ENGINE_PLAYBACK_HWND`). **This rendering has not been verified on an HDR display**, because the test computer does not have one: do not present HDR as a selling point before verifying it.
- DRM-protected content (PlayReady) is not supported: no protection manager is provided to the engine.

## 8. TV, IPTV, radio, network media and casting

- **IPTV**: no list is bundled. The Player fetches the public [Free-TV](https://github.com/Free-TV/IPTV) lists (`playlist.m3u8` and `playlists/playlist_<slug>.m3u8`, 87 countries and seven topics) from `raw.githubusercontent.com` when the user opens them, and keeps the last copy of each in `%LOCALAPPDATA%\MaximusAudio\Iptv` so that a list still opens when GitHub cannot be reached. The repository has no license file: do not bundle a snapshot of it. The user's own M3U lists are saved in `HKCU\Software\MaximusAudio\Player\IptvLists`; the last list chosen is `HKCU\Software\MaximusAudio\Player\IptvList`. Channels are third-party streams: some are geo-blocked, some point to YouTube or Dailymotion pages (opened in the browser). The user is responsible for the rights to the channels they open; the Store listing and the help must say so.
- **IPTV update**: only when the user clicks **Update list**, the Player also reads the [iptv-org](https://github.com/iptv-org/iptv) list of the same country (`iptv-org.github.io/iptv/countries/<code>.m3u`) or of the topic's language (`languages/<code>.m3u`, filtered by category), then sends a short request to every channel of the merged list: at most 64 KB of each HLS list or stream, 4 KB ranged reads of the first and last segments, a single request for YouTube and Dailymotion pages; 16 requests at a time, 6 at most per server, one retry after 1.5 s on HTTP 429 or 503. No media is kept: the samples are only checked for an audio or video signature. DRM-protected streams (SAMPLE-AES, non-identity key formats) are dropped, since the engine has no protection manager (§ 7). The channels that answered are saved as an M3U8 list in `%LOCALAPPDATA%\MaximusAudio\Iptv\Checked` (one file per list; a list of the user is named after a hash of its address) and are deleted with the user's list. iptv-org is released under The Unlicense; its lists are links to third-party streams, not content, and are not bundled either.
- **Radio**: stations are played directly from their servers. The directory is found through DNS (`_api._tcp.radio-browser.info`), with fallback servers.
- **DLNA**: devices are discovered through SSDP on the local network for 2.5 s. A small local HTTP server runs only during a cast and serves only the file being cast. Windows may show a firewall prompt on the first cast.
- **Network media**: the Network source discovers DLNA/UPnP media servers through SSDP on the local network for 3 s each time it opens or is refreshed, then sends the ContentDirectory commands (`GetSearchCapabilities`, `Browse`, `Search`) directly to the servers found; a server that cannot search is read folder by folder. Windows shares are read by Windows (SMB) with the credentials of the user's session: the application asks for and stores no credential. Nothing leaves the local network and no media is copied or cached. Windows may show a firewall prompt on the first discovery. The shared folders added by the user are saved in `HKCU\Software\MaximusAudio\Player\NetworkShares`. NFS, FTP, WebDAV and mDNS are not supported.
- **Miracast**: through the Windows *Connect* screen (`ms-settings-connectabledevices:devicediscovery`).
- **Online players**: not cast. The services reserve this function for their own applications (Chromecast, AirPlay...), and Chromecast is not supported.

## 9. Shipped components

| Component | License | Distribution |
|---|---|---|
| Microsoft Edge WebView2 SDK (`WebView2LoaderStatic.lib`, linked into `MaximusAudio.exe`) | BSD (Microsoft) | Text reproduced in `THIRD-PARTY-NOTICES.txt`, shipped with the installation and in the MSIX package |
| Microsoft Edge WebView2 Runtime | Microsoft | Not redistributed: it is provided by Windows 11 |
| TagLib 2.3.2 (static, no zlib) | MPL 1.1 | Both packages include `TagLib-MPL.txt` and the unmodified `TagLib-source.tar.gz` with UTF8-CPP's Boost license. CMake verifies SHA-512; `MAXIMUS_TAGLIB_PACKAGE` accepts the pinned archive offline. |
| Windows SDK, WDK, C++ runtime (static linking `/MT`) | Microsoft licenses of the SDK and Visual Studio | No file redistributed separately |

The WebView2 SDK is downloaded from NuGet at build time, with a SHA-512 check (`MAXIMUS_WEBVIEW2_PACKAGE` allows building offline).

## 10. Keys, accounts and personal data

- Keys are stored in `HKCU\Software\MaximusAudio\Services`, encrypted with DPAPI for the user's Windows account: `YouTubeApiKey`, `SoundCloudClientId`/`SoundCloudClientSecret` and `TwitchClientId`/`TwitchClientSecret`. The SoundCloud and Twitch OAuth tokens stay in memory until they expire. The public identifiers read from the sites for keyless search stay in memory and are never saved.
- Details of the data sent to each service: `packaging\store\Privacy-Policy.md`.

## 11. Pre-publication checklist

- [ ] Replace `kEmbedHost` with a domain of the publisher.
- [x] Packaged builds block unofficial keyless searches (§ 2 bis), including previously saved preferences, and public proxy fallback. Disable these features in any commercial distribution outside the Store as well.
- [ ] Obtain SoundCloud's commercial agreement, or disable SoundCloud search in the paid version.
- [ ] Choose a licensed lyrics source for the commercial version, or replace the search with opening the user's `.lrc` files.
- [ ] Verify HDR playback on an HDR display before promoting it.
- [ ] Publish `Privacy-Policy.md` at a web address and enter it in Partner Center.
- [ ] Re-read the terms of the services listed at the top of this document.
