#pragma once
// Compliance (see docs/Licenses-and-Third-Party-Services.md): playback goes only through the official embedded players
// (YouTube IFrame API, SoundCloud Widget, Twitch player), shown with their controls, ads and notices. No audio or video
// stream is extracted, downloaded or recorded (the terms of all three services forbid it); only search results (titles
// and links) are kept in memory, for 30 minutes.
// Search uses the user's API keys, encrypted with DPAPI. Without a key, and if the user allows it (Settings, on by
// default), it calls the sites' own undocumented endpoints (YouTube InnerTube, SoundCloud api-v2, Twitch GQL, with the
// client id of their web page): they may change, and their terms do not allow use outside the sites themselves. With
// no query, the SoundCloud and Twitch lists show what is trending and live (same endpoints, same conditions).
// The open catalogs (Podcasts, Audius, Internet Archive: OpenCatalogs.h) are searched through their documented public
// APIs, without key, and their media play in the Media Engine.
#include "Network.h"

#include <chrono>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::online {

enum class Service { None, YouTube, SoundCloud, Twitch, Podcasts, Audius, Archive };
const wchar_t* ServiceName(Service service); // brand names; "Podcasts" is translated by the caller

enum class Content { None, Video, Playlist, Track, Channel, Clip, Vod };
struct ServiceLink {
    Service service = Service::None;
    Content content = Content::None;
    std::wstring id;   // YouTube: video (11 chars) or playlist; Twitch: channel, clip or video number; SoundCloud: page URL
    std::wstring list; // YouTube: playlist attached to a video (&list=)
    int start = 0;     // seconds (&t=, ?start=)
    std::wstring page;
};
// Recognized YouTube, SoundCloud or Twitch page link; service None otherwise (including pages without media).
ServiceLink ParseServiceLink(std::wstring_view url);
int ParseStartTime(std::wstring_view value); // "90", "1m30s", "1h2m3s"; 0 if invalid

// Virtual origin of the embedded pages (served from memory by WebView2, never resolved on the Internet).
inline constexpr wchar_t kEmbedHost[] = L"maximus-audio.example";
inline constexpr wchar_t kEmbedPage[] = L"https://maximus-audio.example/player.html";
// HTML page (UTF-8) of the official player, with a command bridge: the page sends JSON messages
// {"type":"state","state":"ready|playing|paused|buffering|ended|offline|error","title","author","position",
// "duration","error"} and receives {"cmd":"play|pause|seek|volume|next|previous","value":n}. `volume`: 0..100.
std::string EmbedPage(const ServiceLink& link, int volume);
std::wstring JsonQuote(std::wstring_view text); // quoted JSON string, safe inside a <script>

// Integration requirements of the official players, in CSS pixels (DIP): YouTube 200 x 200 (Required Minimum
// Functionality), Twitch 400 x 300 (Embedding Twitch); none for the SoundCloud widget.
struct Viewport {
    int width = 0, height = 0;
};
Viewport MinimumViewport(Service service);
// Can the player stay in the studio panel (`panel`)? No if the area is below the service minimum, nor for a video
// (YouTube, Twitch) while the Player page is hidden: sound must not go on without the picture (YouTube forbids
// separating audio from video).
bool FitsPanel(Service service, Viewport panel, bool pageVisible);
// Overlay window while the Player page is hidden: 16:9, at least 480 x 270 and the service minimum.
Viewport CompactViewport(Service service);

struct WebState {
    std::wstring state, title, author, error;
    double position = 0.0, duration = 0.0;
};
bool ParseWebState(std::wstring_view json, WebState& state);
std::wstring WebCommand(std::wstring_view command, double value = 0.0);

struct SearchResult {
    std::wstring title, author, url, detail; // detail: duration or game (Twitch), date, year
    std::wstring id;                         // service identifier (Twitch channel for its clips and videos)
    std::wstring page;                       // web page of the result when `url` is the media itself (open catalogs)
    double duration = 0.0;                   // seconds, 0 if unknown
    bool live = false;
};
enum class TwitchKind { Channels, Clips, Videos };
std::wstring SearchPageUrl(Service service, std::wstring_view query);
std::wstring YouTubeSearchUrl(std::wstring_view query, std::wstring_view key, int count = 25);
std::wstring SoundCloudSearchUrl(std::wstring_view query, int count = 25);
std::wstring TwitchChannelsUrl(std::wstring_view query, int count = 20);
std::wstring TwitchClipsUrl(std::wstring_view broadcasterId, int count = 20);
std::wstring TwitchVideosUrl(std::wstring_view userId, int count = 20);
std::vector<SearchResult> ParseYouTubeSearch(const net::JsonValue& json);
std::vector<SearchResult> ParseSoundCloudTracks(const net::JsonValue& json);
std::vector<SearchResult> ParseTwitchChannels(const net::JsonValue& json);
std::vector<SearchResult> ParseTwitchClips(const net::JsonValue& json);
std::vector<SearchResult> ParseTwitchVideos(const net::JsonValue& json);
double ParseTwitchDuration(std::wstring_view text);
std::wstring DecodeEntities(std::wstring_view text); // &amp; &quot; &#39; &lt; &gt; &#NN; (YouTube titles)
std::wstring ServiceError(const net::JsonValue& json);

std::string YouTubeWebSearchBody(std::wstring_view query);
std::vector<SearchResult> ParseYouTubeWebSearch(const net::JsonValue& json, size_t limit = 25);
// Scripts of the SoundCloud home page (a-v2.sndcdn.com/assets/*.js), in page order.
std::vector<std::wstring> SoundCloudScripts(std::string_view html);
// Public client id of a web page or script: client_id:"..." (SoundCloud) or clientId="..." (Twitch).
std::wstring WebClientId(std::string_view text);
// SoundCloud home page: client id of the hydration data, {"hydratable":"apiClient","data":{"id":"..."}}.
std::wstring HydrationClientId(std::string_view html);
// Client id carried by every page of twitch.tv, used when its page cannot be read.
inline constexpr wchar_t kTwitchWebClientId[] = L"kimne78kx3ncx6brgo4mv6wki5h1ko";
std::wstring SoundCloudWebSearchUrl(std::wstring_view query, std::wstring_view clientId, int count = 25);
// Browsing without a query: SoundCloud trending tracks (entries {"track":{...}}, read by ParseSoundCloudTracks) and the
// Twitch live streams with the most viewers (data.streams.edges[].node, read by ParseTwitchTopLive).
std::wstring SoundCloudTrendingUrl(std::wstring_view clientId, int count = 30);
std::string TwitchTopLiveQuery(int count = 30);
std::vector<SearchResult> ParseTwitchTopLive(const net::JsonValue& json);
// Twitch GQL query: channels matching `value` (Channels), or clips and videos of the channel `value` (an id).
std::string TwitchWebQuery(TwitchKind kind, std::wstring_view value, int count = 20);
std::vector<SearchResult> ParseTwitchWeb(const net::JsonValue& json, TwitchKind kind);
// The service could not be reached (no network, name resolution, TLS, timeout): `hr` of Search is a WinHTTP error.
bool IsConnectionFailure(HRESULT hr);

// Search results kept in memory (never the media): at most 50 queries for 30 minutes.
class SearchCache {
public:
    using Clock = std::chrono::steady_clock;
    bool Find(const std::wstring& key, std::vector<SearchResult>& results, Clock::time_point now = Clock::now());
    void Store(const std::wstring& key, std::vector<SearchResult> results, Clock::time_point now = Clock::now());
    static constexpr auto kLifetime = std::chrono::minutes(30);
    static constexpr size_t kCapacity = 50;

private:
    struct Item {
        std::wstring key;
        std::vector<SearchResult> results;
        Clock::time_point stored;
    };
    std::mutex lock_;
    std::vector<Item> items_;
};

// User-supplied API keys: HKCU\Software\MaximusAudio\Services, REG_BINARY values encrypted with DPAPI
// (CryptProtectData, bound to the Windows account). Empty text deletes the value.
inline constexpr wchar_t kYouTubeKey[] = L"YouTubeApiKey";
inline constexpr wchar_t kSoundCloudId[] = L"SoundCloudClientId";
inline constexpr wchar_t kSoundCloudSecret[] = L"SoundCloudClientSecret";
inline constexpr wchar_t kTwitchId[] = L"TwitchClientId";
inline constexpr wchar_t kTwitchSecret[] = L"TwitchClientSecret";
std::vector<BYTE> Protect(std::wstring_view secret);
std::wstring Unprotect(const std::vector<BYTE>& data);
std::wstring ReadSecret(const wchar_t* name);
LSTATUS WriteSecret(const wchar_t* name, std::wstring_view value);

// Search as you type: once the text has rested kTypedDelayMs, the Player browses (no text) or searches `query` (the
// text cleaned by text::CleanQuery: NFC, invisible characters removed, Unicode spaces joined and trimmed). A single
// character is too little to search (Wait, nothing happens until Enter), unless it is a word by itself: a Han
// ideograph, a Kana or a Hangul syllable. Characters are counted as the user sees them (an emoji, a flag, a letter
// with its accents are one).
inline constexpr unsigned kTypedDelayMs = 450;
enum class TypedAction { Wait, Browse, Search };
TypedAction ClassifyTyped(std::wstring_view text, std::wstring& query);

// Searches a service (blocking: use a worker thread): official API with the user's keys, otherwise the site's
// endpoints if `keyless`. S_FALSE: no key and `keyless` false, `results` empty. An empty `query` browses instead
// (SoundCloud trending, Twitch live streams by viewers; nothing for YouTube, nor for Twitch clips and videos): through
// the site's endpoints only, so with `keyless`. The open catalogs need no key and ignore `keyless` (an empty query lists
// the Audius trending tracks). The query is cleaned like a typed one; titles and names come back in NFC. The cache keeps
// neither empty results nor the live streams.
HRESULT Search(Service service, TwitchKind kind, std::wstring_view query, bool keyless, std::vector<SearchResult>& results,
               std::wstring& error);

} // namespace maximus_studio::online
