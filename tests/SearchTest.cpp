// Offline test of the online search: parsers fed with trimmed answers of the services (captured from the real endpoints),
// request builders, browsing without a query, tolerant JSON, the HTTP layer against a local server, search-as-you-type.
#include <winsock2.h>
#include <ws2tcpip.h>

#include "OnlineServices.h"
#include "OpenCatalogs.h"
#include "UnicodeText.h"

#include <atomic>
#include <cstdio>
#include <cwchar>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace online = maximus_studio::online;
namespace net = maximus_studio::net;
namespace media = maximus_studio::media;
namespace text = maximus_studio::text;

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
}

net::JsonValue Json(std::string_view text, bool tolerant = false) {
    net::JsonValue value;
    if (!net::ParseJson(text, value, tolerant)) value = net::JsonValue{};
    return value;
}

// api-v2.soundcloud.com/search/tracks?q=lofi
constexpr char kSoundCloudSearch[] = R"json({"collection":[{"kind":"track","id":417474360,"title":"Chill Study Beats - Lofi Hip Hop Mix [2018]","duration":7200255,"streamable":true,"access":null,"policy":"MONETIZE","permalink_url":"https://soundcloud.com/nigeldelviero/chill-study-beats-lofi-hip-hop-mix-2018","user":{"id":154582242,"username":"nigeldelviero"}},{"kind":"track","id":482248920,"title":"Super Mario World Game Over Lo-Fi Hip Hop Remix","duration":238544,"streamable":true,"access":null,"policy":"MONETIZE","permalink_url":"https://soundcloud.com/hephestosmusic/super-mario-world-game-over","user":{"id":25785770,"username":"HephestosMusic"}},{"kind":"track","id":1035841942,"title":"4 A.M Study Session 📚 - [lofi hip hop/chill beats]","duration":3704629,"streamable":true,"access":null,"policy":"ALLOW","permalink_url":"https://soundcloud.com/lofi_girl/4-am-studysession","user":{"id":144868900,"username":"Lofi Girl"}}],"total_results":111863,"next_href":null,"query_urn":"soundcloud:search:253bc9de3e264bcab6d3b74c29660aa3"})json";

// api-v2.soundcloud.com/charts?kind=trending&genre=soundcloud%3Agenres%3Aall-music: every entry wraps its track.
constexpr char kSoundCloudTrending[] = R"json({"genre":"soundcloud:genres:all-music","kind":"trending","collection":[{"track":{"kind":"track","id":2320209185,"title":"GOOSE COAT","duration":170449,"streamable":true,"access":null,"policy":"MONETIZE","permalink_url":"https://soundcloud.com/user-10135919/surf7-goose-coat","user":{"id":335549515,"username":"Surf7"}},"score":0.8540212081628941},{"track":{"kind":"track","id":2274228401,"title":"Nafe Smallz - Know me better (Louca's Groove Edit)  [FREE DL]","duration":331921,"streamable":true,"access":null,"policy":"MONETIZE","permalink_url":"https://soundcloud.com/user-673759314/nafe-smallz-know-me-better","user":{"id":1043284588,"username":"Louca's Groove"}},"score":0.7724970104447617},{"track":{"kind":"track","id":2336237564,"title":"EAZY MF FINGER w/ Richard Finger","duration":222903,"streamable":true,"access":null,"policy":"MONETIZE","permalink_url":"https://soundcloud.com/eazybakedbeats/eazy-mf-finger-1","user":{"id":75385357,"username":"EAZYBAKED"}},"score":0.7424867670973017}]})json";

// End of the home page: hydration data of the page (the id here is made up) then the app scripts.
constexpr char kSoundCloudPage[] = R"html(<script>window.__sc_hydration = [{"hydratable":"anonymousId","data":"259766-495935-249171-667183"},{"hydratable":"geoip","data":{"country_code":"CA","country_name":"Canada"}},{"hydratable":"trackingBrowserTabId","data":"f7a907"},{"hydratable":"apiClient","data":{"id":"AbCdEfGhIjKlMnOpQrStUvWxYz012345","isExpiring":true}}];</script>
<script src="https://a-v2.sndcdn.com/assets/18-50ac21d1.js" crossorigin></script>
<script crossorigin src="https://a-v2.sndcdn.com/assets/58-1ef183d5.js"></script>)html";

// gql.twitch.tv, searchFor(userQuery:"musique", CHANNEL)
constexpr char kTwitchSearch[] = R"json({"data":{"searchFor":{"channels":{"items":[{"id":"487510275","login":"lofigirl","displayName":"LofiGirl","broadcastSettings":{"title":"lofi hip hop radio 📚  beats to relax/study to"},"stream":{"game":{"name":"Music"}}},{"id":"659371450","login":"music_oceane","displayName":"Music_Oceane","broadcastSettings":{"title":"Réglage pour le petit concert de ce soir 20h  | Téléthon Gaming J2 !!"},"stream":{"game":{"name":"Music"}}},{"id":"156801396","login":"jonathanong","displayName":"JonathanOng","broadcastSettings":{"title":"Monday Morning Madness"},"stream":null},{"id":"243472165","login":"kvashena9","displayName":"Kvashena9","broadcastSettings":{"title":"Празднуем 100к фолловеров на канале!❄️ УРАААА"},"stream":{"game":{"name":"Music"}}}]}}},"extensions":{"durationMilliseconds":270,"requestID":"01M93HHG9ERC0SRG2T265QEJ0Q"}})json";

// gql.twitch.tv, query{streams(first:4){...}}: the live streams with the most viewers
constexpr char kTwitchTop[] = R"json({"data":{"streams":{"edges":[{"node":{"id":"318788413912","title":"(!DROPS ON) 🔴 WATCH 2 HOURS = FREE GOLD SKIN! 🔴 FIND GOLD SKIN = $1,000 GIVEAWAY 🔴 DAY 9 of 10 MARATHON! 🔴 !piratetoken","viewersCount":374678,"broadcaster":{"login":"typicalgamer","displayName":"TypicalGamer"},"game":{"name":"Fortnite"}}},{"node":{"id":"319492095975","title":"🔴T1 VS KC RED BULL LEAGUE OF ITS OWN🔴","viewersCount":62442,"broadcaster":{"login":"caedrel","displayName":"Caedrel"},"game":{"name":"League of Legends"}}},{"node":{"id":"321458351582","title":"FREE GOLD SKIN DROPS - FORTNITE LIVE EVENT + NEW SEASON | use code NickEh30 #EpicPartner","viewersCount":58365,"broadcaster":{"login":"nickeh30","displayName":"NickEh30"},"game":{"name":"Fortnite"}}},{"node":{"id":"319620421733","title":"🔥 Friendly Fire 12 🔥(15-03 Uhr) | !spenden !magic !lvm !pizza !xbox !holy !razer !beyerdynamic !merch","viewersCount":49510,"broadcaster":{"login":"pietsmiet","displayName":"PietSmiet"},"game":{"name":"Special Events"}}}]}},"extensions":{"durationMilliseconds":49,"requestID":"01M93HHG190NBZB3216G82W7KP"}})json";

void TestSoundCloud() {
    net::JsonValue search;
    Check(net::ParseJson(kSoundCloudSearch, search, true), "SoundCloud search answer parses");
    const auto tracks = online::ParseSoundCloudTracks(search);
    Check(tracks.size() == 3, "SoundCloud search: three tracks");
    if (tracks.size() == 3) {
        Check(tracks[0].title == L"Chill Study Beats - Lofi Hip Hop Mix [2018]" && tracks[0].author == L"nigeldelviero" &&
                  tracks[0].url == L"https://soundcloud.com/nigeldelviero/chill-study-beats-lofi-hip-hop-mix-2018" &&
                  tracks[0].duration > 7200.0 && tracks[0].duration < 7201.0 && tracks[0].detail == L"2:00:00" && !tracks[0].live,
              "SoundCloud search: title, author, link and duration");
        Check(tracks[1].detail == L"3:58", "SoundCloud search: short duration");
        Check(tracks[2].title == L"4 A.M Study Session \U0001F4DA - [lofi hip hop/chill beats]" && tracks[2].author == L"Lofi Girl",
              "SoundCloud search: emoji in a title");
    }

    net::JsonValue trending;
    Check(net::ParseJson(kSoundCloudTrending, trending, true), "SoundCloud trending answer parses");
    const auto charts = online::ParseSoundCloudTracks(trending);
    Check(charts.size() == 3, "SoundCloud trending: entries are unwrapped");
    if (charts.size() == 3) {
        Check(charts[0].title == L"GOOSE COAT" && charts[0].author == L"Surf7" &&
                  charts[0].url == L"https://soundcloud.com/user-10135919/surf7-goose-coat" && charts[0].detail == L"2:50",
              "SoundCloud trending: first track");
        Check(charts[1].title == L"Nafe Smallz - Know me better (Louca's Groove Edit)  [FREE DL]" && charts[1].author == L"Louca's Groove",
              "SoundCloud trending: punctuation kept");
        Check(charts[2].author == L"EAZYBAKED", "SoundCloud trending: last track");
    }

    const auto skipped = online::ParseSoundCloudTracks(Json(R"json({"collection":[
        {"title":"blocked policy","policy":"BLOCK","permalink_url":"https://soundcloud.com/some-artist/blocked-policy"},
        {"title":"blocked access","access":"blocked","permalink_url":"https://soundcloud.com/some-artist/blocked-access"},
        {"title":"not streamable","streamable":false,"permalink_url":"https://soundcloud.com/some-artist/not-streamable"},
        {"title":"other site","permalink_url":"https://example.org/some-artist/other-site"},
        {"title":"no link"},
        {"track":{"title":"wrapped but blocked","policy":"BLOCK","permalink_url":"https://soundcloud.com/some-artist/wrapped"},"score":1},
        {"track":null,"score":1}, 7, "text", null,
        {"title":"kept","permalink_url":"https://soundcloud.com/some-artist/kept-track"}]})json"));
    Check(skipped.size() == 1 && skipped[0].title == L"kept", "SoundCloud: blocked, unplayable and foreign entries are skipped");

    Check(online::ParseSoundCloudTracks(Json(R"({"collection":[]})")).empty() && online::ParseSoundCloudTracks(Json("[]")).empty() &&
              online::ParseSoundCloudTracks(Json(R"({"collection":"x"})")).empty() && online::ParseSoundCloudTracks(net::JsonValue{}).empty() &&
              online::ParseSoundCloudTracks(Json(R"({"errors":[{"error_message":"401 - Unauthorized"}]})")).empty(),
          "SoundCloud: empty, malformed or error answers give no result");

    // The title keeps its emoji whether the service writes it raw or as a surrogate pair escape.
    const auto escaped = online::ParseSoundCloudTracks(
        Json(R"json({"collection":[{"title":"a \ud83d\udcda b","permalink_url":"https://soundcloud.com/some-artist/escaped"}]})json"));
    Check(escaped.size() == 1 && escaped[0].title == L"a \U0001F4DA b", "SoundCloud: escaped emoji");
}

void TestSoundCloudClient() {
    Check(online::HydrationClientId(kSoundCloudPage) == L"AbCdEfGhIjKlMnOpQrStUvWxYz012345", "hydration client id");
    Check(online::HydrationClientId(R"({"hydratable": "apiClient", "data": {"id": "AbCdEfGhIjKlMnOpQrStUvWxYz012345"}})") ==
              L"AbCdEfGhIjKlMnOpQrStUvWxYz012345",
          "hydration client id with spaces");
    Check(online::HydrationClientId(R"({"hydratable":"apiClient","data":{"id":"short"}})").empty() &&
              online::HydrationClientId(R"({"hydratable":"apiClient","data":{"id":12345678901234567890}})").empty() &&
              online::HydrationClientId(R"({"hydratable":"apiClient","data":null})").empty() &&
              online::HydrationClientId(R"({"hydratable":"anonymousId","data":{"id":"AbCdEfGhIjKlMnOpQrStUvWxYz012345"}})").empty() &&
              online::HydrationClientId("").empty() && online::HydrationClientId("\"apiClient\"").empty(),
          "hydration client id: wrong, missing or truncated data");
    // A first mention without data does not hide the one that has it.
    const std::string apart = std::string("\"apiClient\"") + std::string(300, ' ') +
                              R"({"hydratable":"apiClient","data":{"id":"AbCdEfGhIjKlMnOpQrStUvWxYz012345"}})";
    Check(online::HydrationClientId(apart) == L"AbCdEfGhIjKlMnOpQrStUvWxYz012345", "hydration client id: second mention");
    const auto scripts = online::SoundCloudScripts(kSoundCloudPage);
    Check(scripts.size() == 2 && scripts.back() == L"https://a-v2.sndcdn.com/assets/58-1ef183d5.js", "SoundCloud scripts of the page");

    Check(online::SoundCloudTrendingUrl(L"ID", 30) ==
              L"https://api-v2.soundcloud.com/charts?kind=trending&genre=soundcloud%3Agenres%3Aall-music&limit=30&client_id=ID",
          "trending request");
    Check(online::SoundCloudTrendingUrl(L"a b&", 0).find(L"&limit=1&client_id=a%20b%26") != std::wstring::npos &&
              online::SoundCloudTrendingUrl(L"ID", 500).find(L"&limit=50&") != std::wstring::npos,
          "trending request: count bounded, client id escaped");
}

void TestTwitch() {
    net::JsonValue search;
    Check(net::ParseJson(kTwitchSearch, search, true), "Twitch search answer parses");
    const auto channels = online::ParseTwitchWeb(search, online::TwitchKind::Channels);
    Check(channels.size() == 4, "Twitch search: four channels");
    if (channels.size() == 4) {
        Check(channels[0].title == L"LofiGirl" && channels[0].url == L"https://www.twitch.tv/lofigirl" && channels[0].detail == L"Music" &&
                  channels[0].author == L"lofi hip hop radio \U0001F4DA  beats to relax/study to" && channels[0].live && channels[0].id == L"487510275",
              "Twitch search: live channel");
        Check(channels[1].author == L"Réglage pour le petit concert de ce soir 20h  | Téléthon Gaming J2 !!", "Twitch search: accents");
        Check(channels[2].title == L"Kvashena9" && channels[2].author == L"Празднуем 100к фолловеров на канале!\u2744\uFE0F УРАААА",
              "Twitch search: Cyrillic title");
        Check(channels[3].title == L"JonathanOng" && !channels[3].live && channels[3].detail.empty(), "Twitch search: offline channel comes last");
    }

    net::JsonValue top;
    Check(net::ParseJson(kTwitchTop, top, true), "Twitch top answer parses");
    const auto live = online::ParseTwitchTopLive(top);
    Check(live.size() == 4, "Twitch top: four streams");
    if (live.size() == 4) {
        Check(live[0].title == L"TypicalGamer" && live[0].url == L"https://www.twitch.tv/typicalgamer" && live[0].detail == L"Fortnite" &&
                  live[0].live && live[0].author.starts_with(L"(!DROPS ON) \U0001F534 WATCH 2 HOURS") && live[0].author.ends_with(L"!piratetoken"),
              "Twitch top: channel, stream title, game");
        Check(live[1].title == L"Caedrel" && live[1].detail == L"League of Legends" && live[1].author == L"\U0001F534T1 VS KC RED BULL LEAGUE OF ITS OWN\U0001F534",
              "Twitch top: order of the viewers kept");
        Check(live[3].url == L"https://www.twitch.tv/pietsmiet" && live[3].detail == L"Special Events", "Twitch top: last stream");
    }

    const auto odd = online::ParseTwitchTopLive(Json(R"json({"data":{"streams":{"edges":[
        {"node":{"title":"no broadcaster","game":{"name":"X"}}},
        {"node":null}, {"cursor":"x"}, 5, null,
        {"node":{"title":"bad login","broadcaster":{"login":"not a login!","displayName":"Bad"}}},
        {"node":{"title":"no name","broadcaster":{"login":"SomeOne_1"},"game":null}}]}}})json"));
    Check(odd.size() == 1 && odd[0].title == L"someone_1" && odd[0].url == L"https://www.twitch.tv/someone_1" && odd[0].author == L"no name" &&
              odd[0].detail.empty(),
          "Twitch top: incomplete entries are skipped, login lower-cased");
    Check(online::ParseTwitchTopLive(Json(R"({"data":{"streams":{"edges":[]}}})")).empty() &&
              online::ParseTwitchTopLive(Json(R"({"data":{"streams":null}})")).empty() &&
              online::ParseTwitchTopLive(Json(R"({"data":null})")).empty() && online::ParseTwitchTopLive(Json("[]")).empty() &&
              online::ParseTwitchTopLive(net::JsonValue{}).empty() &&
              online::ParseTwitchTopLive(Json(R"({"errors":[{"message":"service timeout"}],"data":null})")).empty(),
          "Twitch top: empty, malformed or error answers give no result");
    Check(online::ServiceError(Json(R"({"errors":[{"message":"service timeout"}],"data":null})")) == L"service timeout" &&
              online::ServiceError(Json(R"({"error":"Bad Request","status":400,"message":"invalid client id"})")) == L"invalid client id",
          "Twitch: error messages of the service");
    Check(online::ParseTwitchWeb(Json(R"({"data":{"searchFor":{"channels":{"items":[]}}}})"), online::TwitchKind::Channels).empty() &&
              online::ParseTwitchWeb(Json(R"({"data":{"searchFor":null}})"), online::TwitchKind::Channels).empty() &&
              online::ParseTwitchWeb(Json(R"({"data":{"searchFor":{"channels":{"items":[{"login":"x y"},{"displayName":"no login"}]}}}})"),
                                     online::TwitchKind::Channels).empty(),
          "Twitch search: no channel");

    const net::JsonValue body = Json(online::TwitchTopLiveQuery(4));
    Check(online::TwitchTopLiveQuery(4) ==
              R"({"query":"query{streams(first:4){edges{node{id title viewersCount broadcaster{login displayName} game{name}}}}}"})",
          "Twitch top: GraphQL body");
    Check(body.kind == net::JsonValue::Kind::Object && online::TwitchTopLiveQuery(0).find("streams(first:1)") != std::string::npos &&
              online::TwitchTopLiveQuery(5000).find("streams(first:100)") != std::string::npos,
          "Twitch top: count bounded");
    Check(online::kTwitchWebClientId[0] != 0 && std::wcslen(online::kTwitchWebClientId) == 30, "Twitch: fallback client id");
    Check(online::WebClientId(R"(<script>window.__twilightBuildID="x";clientId="kimne78kx3ncx6brgo4mv6wki5h1ko",a</script>)") ==
              online::kTwitchWebClientId,
          "Twitch: client id of the page");
}

void TestTolerantJson() {
    net::JsonValue value;
    // Titles cut in the middle of an emoji come as lone surrogates, some services leave raw control characters.
    constexpr char lowHigh[] = R"({"t":"cut \ud83d","u":"\udcda start","v":"x\ud83d\u0041y"})";
    Check(!net::ParseJson(lowHigh, value), "strict JSON refuses a lone surrogate");
    Check(net::ParseJson(lowHigh, value, true) && value.String(L"t") == L"cut \uFFFD" && value.String(L"u") == L"\uFFFD start" &&
              value.String(L"v") == L"x\uFFFDAy",
          "tolerant JSON: lone surrogates become U+FFFD");
    Check(!net::ParseJson("{\"t\":\"a\tb\"}", value) && net::ParseJson("{\"t\":\"a\tb\nc\"}", value, true) && value.String(L"t") == L"a\tb\nc",
          "tolerant JSON: raw control characters");
    Check(!net::ParseJson(R"({"t":"a\qb"})", value) && net::ParseJson(R"({"t":"a\qb\/c"})", value, true) && value.String(L"t") == L"aqb/c",
          "tolerant JSON: unknown escape");
    Check(net::ParseJson("{\"t\":\"\xF0\x9F\x93\x9A ok\"}", value, true) && value.String(L"t") == L"\U0001F4DA ok" &&
              net::ParseJson("{\"t\":\"bad \xFF byte\"}", value, true) && value.String(L"t").size() == 10,
          "tolerant JSON: UTF-8 and invalid bytes");
    Check(!net::ParseJson(R"({"t":"\u12G4"})", value, true) && !net::ParseJson(R"({"t":"abc)", value, true) &&
              !net::ParseJson(R"({"collection":[{"title":"x")", value, true) && !net::ParseJson("", value, true) &&
              !net::ParseJson("{\"a\":1} x", value, true) && !net::ParseJson(R"({"a":})", value, true) &&
              !net::ParseJson(std::string(100, '[') + std::string(100, ']'), value, true),
          "tolerant JSON still refuses truncated or broken documents");
    Check(online::ParseSoundCloudTracks(Json(R"({"collection":[{"title":"x \ud83d","permalink_url":"https://soundcloud.com/some-artist/cut-title"}]})", true))
                  .size() == 1,
          "a lone surrogate no longer loses the whole answer");
}

void TestTypedSearch() {
    std::wstring query = L"unchanged";
    using Action = online::TypedAction;
    Check(online::ClassifyTyped(L"", query) == Action::Browse && query.empty(), "typed: no text browses");
    Check(online::ClassifyTyped(L" \t ", query) == Action::Browse && query.empty(), "typed: blanks browse");
    Check(online::ClassifyTyped(L"a", query) == Action::Wait && query == L"a", "typed: one character waits");
    Check(online::ClassifyTyped(L"  a  ", query) == Action::Wait && query == L"a", "typed: one character between blanks waits");
    Check(online::ClassifyTyped(L"ab", query) == Action::Search && query == L"ab", "typed: two characters search");
    Check(online::ClassifyTyped(L"  lofi beats ", query) == Action::Search && query == L"lofi beats", "typed: query is trimmed");
    Check(online::kTypedDelayMs >= 250 && online::kTypedDelayMs <= 1000, "typed: short pause before searching");
    // Characters as the user sees them: one emoji, one accented letter, one flag are one character and wait.
    Check(online::ClassifyTyped(L"\U0001F3A4", query) == Action::Wait && query == L"\U0001F3A4", "typed: one emoji waits");
    Check(online::ClassifyTyped(L"\U0001F469\u200D\U0001F3A4", query) == Action::Wait && query == L"\U0001F469\u200D\U0001F3A4",
          "typed: one ZWJ emoji sequence waits and keeps its joiner");
    Check(online::ClassifyTyped(L"\U0001F1EF\U0001F1F5", query) == Action::Wait, "typed: one flag waits");
    Check(online::ClassifyTyped(L"e\u0301", query) == Action::Wait && query == L"\u00E9", "typed: a decomposed letter is one character, composed");
    Check(online::ClassifyTyped(L"\U0001F3A4\U0001F3B6", query) == Action::Search, "typed: two emoji search");
    // A Han ideograph, a kana or a Hangul syllable is a word by itself.
    Check(online::ClassifyTyped(L"\u4E2D", query) == Action::Search && online::ClassifyTyped(L"\u30C7", query) == Action::Search &&
              online::ClassifyTyped(L"\uD55C", query) == Action::Search && online::ClassifyTyped(L"\U00020BB7", query) == Action::Search,
          "typed: one CJK, kana, Hangul or extension B character searches");
    Check(online::ClassifyTyped(L"\u30FB", query) == Action::Wait, "typed: the katakana middle dot alone waits");
    // Invisible characters and Unicode spaces typed or pasted.
    Check(online::ClassifyTyped(L"\u200B\u200Ba\u200B", query) == Action::Wait && query == L"a", "typed: zero-width spaces do not count");
    Check(online::ClassifyTyped(L"\u00A0\u3000\u2003\uFEFF", query) == Action::Browse && query.empty(), "typed: Unicode spaces alone browse");
    Check(online::ClassifyTyped(L"\u00A0dua\u00A0\u00A0lipa\u3000", query) == Action::Search && query == L"dua lipa",
          "typed: Unicode spaces are joined and trimmed");
}

// Unicode core of the Player and Auto EQ searches.
void TestUnicodeText() {
    Check(text::CleanQuery(L"  dua\u00A0\u00A0lipa\u200B\u3000\uFEFF ") == L"dua lipa", "clean: spaces of every kind, ZWSP and BOM");
    Check(text::CleanQuery(L"Beyonce\u0301") == L"Beyonc\u00E9" && text::CleanQuery(L"\u1100\u1161") == L"\uAC00", "clean: NFC (Latin and Hangul jamo)");
    Check(text::CleanQuery(L"a\xD800" L"b\xDC00") == L"ab", "clean: lone surrogates removed");
    Check(text::CleanQuery(L"\u202Edua\u202C li\u00ADpa\u2066") == L"dua lipa", "clean: bidi controls and soft hyphen removed");
    Check(text::CleanQuery(L"line1\r\nline2\tx\u2028y") == L"line1 line2 x y", "clean: line breaks and tabs become spaces");
    Check(text::CleanQuery(L"\U0001F469\u200D\U0001F3A4 \u2764\uFE0F \u0645\u06CC\u200C\u062E\u0648\u0627\u0647\u0645") ==
              L"\U0001F469\u200D\U0001F3A4 \u2764\uFE0F \u0645\u06CC\u200C\u062E\u0648\u0627\u0647\u0645",
          "clean: ZWJ, ZWNJ and variation selectors stay");
    Check(text::IsWellFormed(L"\U0001F3A4 ok") && !text::IsWellFormed(L"a\xD83D") && !text::IsWellFormed(L"\xDC00" L"a"), "well-formed UTF-16");
    Check(text::Nfc(L"e\u0301") == L"\u00E9" && text::Nfc(L"a\xDC00" L"b") == L"ab" && text::Nfc(L"").empty(), "NFC");
    Check(text::CodePoints(L"a\U0001F3A4\u00E9") == 3 && text::CodePoints(L"") == 0, "code points");
    struct Count {
        const wchar_t* text;
        size_t graphemes;
    };
    const Count counts[] = {{L"a", 1}, {L"dua", 3}, {L"e\u0301", 1}, {L"\U0001F469\u200D\U0001F3A4", 1}, {L"\U0001F1EF\U0001F1F5", 1},
                            {L"\U0001F1EF\U0001F1F5\U0001F1EB\U0001F1F7", 2}, {L"\U0001F44D\U0001F3FD", 1}, {L"\u2764\uFE0F", 1},
                            {L"\u1100\u1161\u11A8", 1}, {L"\U0001F3F4\U000E0067\U000E0062\U000E0065\U000E006E\U000E0067\U000E007F", 1},
                            {L"\u30C7\u30E5\u30A2", 3}, {L"", 0}};
    for (const Count& c : counts) {
        if (text::Graphemes(c.text) != c.graphemes) {
            std::fprintf(stderr, "FAIL: graphemes of case %zu: %zu, expected %zu\n", static_cast<size_t>(&c - counts), text::Graphemes(c.text), c.graphemes);
            ++g_failures;
        }
    }
    Check(text::FirstCodePoint(L"\U0001F3A4x") == 0x1F3A4 && text::FirstCodePoint(L"") == 0, "first code point");
    Check(text::IsIdeographic(0x30C7) && text::IsIdeographic(0x4E2D) && text::IsIdeographic(0xAC00) && text::IsIdeographic(0x20BB7) &&
              !text::IsIdeographic(0x30FB) && !text::IsIdeographic(L'a') && !text::IsIdeographic(0x1F3A4) && !text::IsIdeographic(0x0627),
          "ideographic characters");
    Check(text::IsSpace(0x00A0) && text::IsSpace(0x3000) && text::IsSpace(0x2028) && !text::IsSpace(0x200B) && !text::IsSpace(L'a'), "Unicode spaces");
    Check(text::IsInvisible(0x200B) && text::IsInvisible(0xFEFF) && text::IsInvisible(0x202E) && text::IsInvisible(0x00AD) &&
              !text::IsInvisible(0x200D) && !text::IsInvisible(0x200C) && !text::IsInvisible(0xFE0F) && !text::IsInvisible(L' '),
          "invisible characters (ZWJ, ZWNJ and variation selectors are not)");
    Check(text::Lower(L"\u00C9COUTE DUA LIPA \u03A9 \u0414\u0423\u0410") == L"\u00E9coute dua lipa \u03C9 \u0434\u0443\u0430", "lowercase in every script");
    Check(text::RepairMojibake(L"Beyonc\u00C3\u00A9") == L"Beyonc\u00E9" && text::RepairMojibake(L"don\u00E2\u20AC\u2122t") == L"don\u2019t" &&
              text::RepairMojibake(L"a \u00E2\u20AC\u201C b") == L"a \u2013 b" &&
              text::RepairMojibake(L"\u00E3\u0192\u2021\u00E3\u0192\u00A5\u00E3\u201A\u00A2") == L"\u30C7\u30E5\u30A2",
          "mojibake: UTF-8 read as Windows-1252 is repaired (accents, quotes, dashes, kana)");
    for (const wchar_t* kept : {L"caf\u00E9", L"S\u00C3O PAULO", L"Beyonc\u00E9", L"dua lipa", L"\u30C7\u30E5\u30A2", L"\u00C3", L"\u0130brahim", L""})
        Check(text::RepairMojibake(kept) == kept, "mojibake: real text is left as it is");
    Check(text::FoldKey(L"D\u00DCA L\u00CDPA") == L"dualipa" && text::FoldKey(L"Stra\u00DFe \u0152uvre") == L"strasseoeuvre" &&
              text::FoldKey(L"\uFF83\uFF9E\uFF6D\uFF71") == L"\u30C7\u30E5\u30A2" &&
              text::FoldKey(L"\u062F\u0648\u0627 \u0644\u064A\u0628\u0627") == L"\u062F\u0648\u0627\u0644\u064A\u0628\u0627" &&
              text::FoldKey(L"\U0001D403\U0001D42E\U0001D41A \U0001F3A4") == L"dua",
          "fold keys: accents, ß, Œ, halfwidth kana, Arabic, math letters and emoji");
    Check(text::Words(L" dua\u3000lipa \u00A0 \U0001F3A4 ") == std::vector<std::wstring>{L"dua", L"lipa", L"\U0001F3A4"}, "words split on Unicode spaces");
    Check(text::Contains(L"Dua Lipa \u2013 Don\u2019t Start Now", L"dua lipa") && text::Contains(L"Beyonc\u00E9", L"beyonce") &&
              text::Contains(L"Beyonce\u0301", L"BEYONC\u00C9") && text::Contains(L"\uFF24\uFF35\uFF21 \uFF2C\uFF29\uFF30\uFF21", L"dua") &&
              text::Contains(L"\u30C7\u30E5\u30A2\u30FB\u30EA\u30D1", L"\u30EA\u30D1") && text::Contains(L"Dua Lipa", L"") &&
              text::Contains(L"\u062F\u0648\u0627 \u0644\u064A\u0628\u0627", L"\u0644\u064A\u0628\u0627"),
          "contains ignores case, accents, width and normalization, in every script");
    Check(!text::Contains(L"Dua Lipa", L"dula") && !text::Contains(L"x", L"xy") && !text::Contains(L"", L"a"), "contains: absent text");
    Check(text::CompareNames(L"Track 2", L"Track 10") < 0 && text::CompareNames(L"\u00E9cole", L"ecole") != 0 && text::CompareNames(L"a", L"a") == 0 &&
              (text::CompareNames(L"abc", L"ABC") < 0) == (text::CompareNames(L"ABC", L"abc") > 0) && text::CompareNames(L"\u00C9t\u00E9", L"Zoo") < 0,
          "names compare in the user's order, digits as numbers, ties broken");
}

void TestSearchWithoutNetwork() {
    std::vector<online::SearchResult> results{{}};
    std::wstring error = L"x";
    Check(online::Search(online::Service::None, online::TwitchKind::Channels, L"a", true, results, error) == E_INVALIDARG && results.empty() &&
              error.empty(),
          "Search: unknown service");
    results.assign(1, {});
    Check(online::Search(online::Service::YouTube, online::TwitchKind::Channels, L"", true, results, error) == S_OK && results.empty(),
          "Search: nothing to browse on YouTube");
    Check(online::Search(online::Service::Twitch, online::TwitchKind::Clips, L"", true, results, error) == S_OK && results.empty() &&
              online::Search(online::Service::Twitch, online::TwitchKind::Videos, L"", true, results, error) == S_OK && results.empty(),
          "Search: Twitch clips and videos need a channel");
    Check(online::Search(online::Service::SoundCloud, online::TwitchKind::Channels, L"", false, results, error) == S_FALSE && results.empty() &&
              online::Search(online::Service::Twitch, online::TwitchKind::Channels, L"", false, results, error) == S_FALSE && results.empty(),
          "Search: browsing only goes through the site's endpoints, so it needs the keyless setting");

    Check(online::IsConnectionFailure(HRESULT_FROM_WIN32(12002)) && online::IsConnectionFailure(HRESULT_FROM_WIN32(12007)) &&
              online::IsConnectionFailure(HRESULT_FROM_WIN32(12029)) && online::IsConnectionFailure(HRESULT_FROM_WIN32(12175)),
          "connection failures: timeout, name, connect, TLS");
    Check(!online::IsConnectionFailure(S_OK) && !online::IsConnectionFailure(S_FALSE) && !online::IsConnectionFailure(E_FAIL) &&
              !online::IsConnectionFailure(HRESULT_FROM_WIN32(ERROR_INVALID_DATA)) && !online::IsConnectionFailure(HRESULT_FROM_WIN32(12000)) &&
              !online::IsConnectionFailure(HRESULT_FROM_WIN32(12200)) && !online::IsConnectionFailure(HRESULT_FROM_WIN32(ERROR_NOT_FOUND)),
          "answers of the service and other errors are not connection failures");
}

// Answers of the open catalogs for "dua lipa", shaped like the real ones (iTunes Search API, Audius v1, Internet Archive
// advancedsearch and metadata), with text in many scripts and entries every parser must skip.
constexpr char kPodcastEpisodes[] = R"json(

{"resultCount":8,"results":[
{"wrapperType":"podcastEpisode","kind":"podcast-episode","trackId":1000654321012,"trackName":"Dua Lipa: “Radical Optimism” ✨ — l’entretien","collectionName":"At Your Service with Dua Lipa","episodeUrl":"https://traffic.megaphone.fm/DUA1234567890.mp3?updated=1717000000","trackViewUrl":"https://podcasts.apple.com/us/podcast/dua-lipa/id1588400088?i=1000654321012","trackTimeMillis":2722000,"releaseDate":"2024-05-03T07:00:00Z"},
{"wrapperType":"podcastEpisode","trackId":1000600000001,"trackName":"デュア・リパ特集 🎧","collectionName":"J-POP ラジオ","episodeUrl":"https://example.org/jp/ep1.m4a","trackViewUrl":"https://podcasts.apple.com/jp/podcast/x/id1?i=1000600000001","trackTimeMillis":1800000,"releaseDate":"2023-11-20T09:30:00Z"},
{"wrapperType":"podcastEpisode","trackId":1000600000002,"trackName":"دوا ليبا: قصة نجاح","collectionName":"بودكاست الموسيقى","episodeUrl":"https://example.org/ar/ep2.mp3","releaseDate":"2022-02-01T00:00:00Z"},
{"wrapperType":"podcastEpisode","trackId":1000600000003,"trackName":"Beyonce\u0301 & Dua Lipa\u200b: duet\ufeff","collectionName":"Pop \u00a0 Talk","episodeUrl":"https://example.org/ep3.mp3","trackViewUrl":"javascript:alert(1)","trackTimeMillis":0},
{"wrapperType":"podcastEpisode","trackName":"duplicate","episodeUrl":"https://example.org/ep3.mp3"},
{"wrapperType":"podcastEpisode","trackName":"not a web link","episodeUrl":"file:///C:/x.mp3"},
{"wrapperType":"podcastEpisode","trackName":"\u200b","episodeUrl":"https://example.org/notitle.mp3"},
{"wrapperType":"track","trackName":"a song, not an episode","episodeUrl":"https://example.org/song.mp3"}]}
)json";

constexpr char kAudiusTracks[] = R"json({"data":[
{"id":"D7KyD","title":"Dua Lipa – Levitating (Remix) 🚀","duration":203,"genre":"Electronic","permalink":"/djnova/dua-lipa-levitating-remix","is_streamable":true,"user":{"name":"DJ Nová","handle":"djnova"}},
{"id":"Pq2Ws","title":"Houdini (デュア・リパ cover)","duration":185,"genre":"Pop","permalink":"/sakura/houdini-cover","user":{"name":"","handle":"さくら"}},
{"id":"gAt3d","title":"Gated","access":{"stream":false,"download":false},"user":{"name":"x"}},
{"id":"dEl01","title":"Deleted","is_delete":true},
{"id":"nOsTr","title":"Not streamable","is_streamable":false},
{"id":"D7KyD","title":"duplicate"},
{"id":"bad id!","title":"Bad id"},
{"id":"Zz9Yx","title":"Physical ✨","duration":0,"permalink":"bad permalink","access":{"stream":true},"user":{"handle":"cafe\u0301"}}]})json";

constexpr char kAudiusTrending[] = R"json({"data":[{"id":"Tr3nd","title":"Trending ★","duration":61,"permalink":"/a/b","user":{"name":"Ａｒｔｉｓｔ"}}]})json";

constexpr char kArchiveSearch[] = R"json({"responseHeader":{"status":0},"response":{"numFound":420,"start":0,"docs":[
{"identifier":"dualipadontstartnow_202002","title":"Dua Lipa - Don’t Start Now","creator":"Dua Lipa","mediatype":"audio","year":"2020"},
{"identifier":"glastonbury-2024-dua-lipa","title":["Glastonbury 2024 – Dua Lipa 🎤","alt"],"creator":["BBC","Glastonbury Festival","Third"],"mediatype":"movies","year":2024},
{"identifier":"ibrahim-tatlises-1990","title":"İbrahim Tatlıses – Mavi Mavi","mediatype":"audio"},
{"identifier":"../etc","title":"bad"},
{"identifier":"dualipadontstartnow_202002","title":"duplicate"},
{"identifier":"no-title-item","mediatype":"audio"}]}})json";

constexpr char kArchiveAudio[] = R"json({"files":[
{"name":"Dua Lipa - Don’t Start Now.flac","format":"Flac","track":"1"},
{"name":"02 Physical.mp3","format":"VBR MP3","title":"Physical","track":"2/3"},
{"name":"01 Don’t Start Now.mp3","format":"VBR MP3","title":"Don’t Start Now ✨","track":"1/3"},
{"name":"CD 2/03 Levitating (feat. DaBaby).mp3","format":"VBR MP3","track":"3"},
{"name":"secret.mp3","format":"VBR MP3","private":"true","track":"4"},
{"name":"../escape.mp3","format":"VBR MP3","track":"5"},
{"name":"64kb.mp3","format":"64Kbps MP3","track":"1"},
{"name":"cover.jpg","format":"JPEG"},
{"name":"video.mp4","format":"h.264"}]})json";

constexpr char kArchiveVideo[] = R"json({"files":[
{"name":"Live à Paris/Concert #10.mp4","format":"h.264"},
{"name":"Live à Paris/Concert #1.ogv","format":"Ogg Video"},
{"name":"Live à Paris/Concert #2.mp4","format":"h.264"},
{"name":"Live à Paris/Concert #1.mp4","format":"h.264"},
{"name":"thumb.jpg","format":"JPEG Thumb"}]})json";

void TestCatalogParsers() {
    const std::wstring dot = L"  \u00B7  ";
    const auto podcasts = online::ParsePodcastEpisodes(Json(kPodcastEpisodes, true));
    Check(podcasts.size() == 4, "Podcasts: four episodes (duplicate, non-web link, empty title and other kinds skipped)");
    if (podcasts.size() == 4) {
        Check(podcasts[0].title == L"Dua Lipa: \u201CRadical Optimism\u201D \u2728 \u2014 l\u2019entretien" &&
                  podcasts[0].author == L"At Your Service with Dua Lipa" &&
                  podcasts[0].url == L"https://traffic.megaphone.fm/DUA1234567890.mp3?updated=1717000000" &&
                  podcasts[0].page == L"https://podcasts.apple.com/us/podcast/dua-lipa/id1588400088?i=1000654321012" &&
                  podcasts[0].id == L"1000654321012" && podcasts[0].duration == 2722.0 && podcasts[0].detail == L"45:22" + dot + L"2024-05-03",
              "Podcasts: episode of the publisher's server, its Apple page, duration and date");
        Check(podcasts[1].title == L"\u30C7\u30E5\u30A2\u30FB\u30EA\u30D1\u7279\u96C6 \U0001F3A7" && podcasts[1].author == L"J-POP \u30E9\u30B8\u30AA" &&
                  podcasts[1].detail == L"30:00" + dot + L"2023-11-20",
              "Podcasts: Japanese title and show");
        Check(podcasts[2].title == L"\u062F\u0648\u0627 \u0644\u064A\u0628\u0627: \u0642\u0635\u0629 \u0646\u062C\u0627\u062D" && podcasts[2].page.empty() &&
                  podcasts[2].duration == 0.0 && podcasts[2].detail == L"2022-02-01",
              "Podcasts: Arabic title, no page, unknown duration");
        Check(podcasts[3].title == L"Beyonc\u00E9 & Dua Lipa: duet" && podcasts[3].author == L"Pop Talk" && podcasts[3].page.empty() && podcasts[3].detail.empty(),
              "Podcasts: NFC, invisible characters removed, spaces joined, a script link is not a page");
    }
    Check(online::ParsePodcastEpisodes(Json(R"({"resultCount":0,"results":[]})")).empty() && online::ParsePodcastEpisodes(Json("[]")).empty() &&
              online::ParsePodcastEpisodes(Json(R"({"errorMessage":"Invalid value(s) for key(s): [mediaType]"})")).empty(),
          "Podcasts: empty or error answers");

    const auto tracks = online::ParseAudiusTracks(Json(kAudiusTracks));
    Check(tracks.size() == 3, "Audius: three tracks (gated, deleted, not streamable, duplicate and bad ids skipped)");
    if (tracks.size() == 3) {
        Check(tracks[0].id == L"D7KyD" && tracks[0].url == L"https://api.audius.co/v1/tracks/D7KyD/stream?app_name=MaximusAudio" &&
                  tracks[0].title == L"Dua Lipa \u2013 Levitating (Remix) \U0001F680" && tracks[0].author == L"DJ Nov\u00E1" &&
                  tracks[0].page == L"https://audius.co/djnova/dua-lipa-levitating-remix" && tracks[0].detail == L"3:23" + dot + L"Electronic",
              "Audius: stream of the API naming the app, artist, page, duration and genre");
        Check(tracks[1].author == L"\u3055\u304F\u3089" && tracks[1].title == L"Houdini (\u30C7\u30E5\u30A2\u30FB\u30EA\u30D1 cover)" &&
                  tracks[1].detail == L"3:05" + dot + L"Pop",
              "Audius: the handle stands for an empty name");
        Check(tracks[2].id == L"Zz9Yx" && tracks[2].page.empty() && tracks[2].author == L"caf\u00E9" && tracks[2].detail.empty(),
              "Audius: bad permalink, NFC handle, nothing to detail");
    }
    Check(online::ParseAudiusTracks(Json(R"({"data":[]})")).empty() && online::ParseAudiusTracks(Json(R"({"data":null})")).empty() &&
              online::ParseAudiusTracks(Json("{}")).empty(),
          "Audius: empty answers");

    const auto items = online::ParseArchiveSearch(Json(kArchiveSearch));
    Check(items.size() == 4, "Archive: four items (bad identifier and duplicate skipped)");
    if (items.size() == 4) {
        Check(items[0].id == L"dualipadontstartnow_202002" && items[0].url == L"https://archive.org/details/dualipadontstartnow_202002" &&
                  items[0].page == items[0].url && items[0].title == L"Dua Lipa - Don\u2019t Start Now" && items[0].author == L"Dua Lipa" &&
                  items[0].detail == L"2020",
              "Archive: audio item, its page, creator and year");
        Check(items[1].title == L"Glastonbury 2024 \u2013 Dua Lipa \U0001F3A4" && items[1].author == L"BBC, Glastonbury Festival" &&
                  items[1].detail == maximus_studio::Tr(L"Video") + dot + L"2024",
              "Archive: title and creators given as arrays, numeric year, video item");
        Check(items[2].title == L"\u0130brahim Tatl\u0131ses \u2013 Mavi Mavi" && items[2].author.empty() && items[2].detail.empty(), "Archive: Turkish title");
        Check(items[3].title == L"no-title-item", "Archive: the identifier stands for a missing title");
    }

    const std::wstring id = L"dualipadontstartnow_202002", base = L"https://archive.org/download/dualipadontstartnow_202002/";
    const auto audio = online::ParseArchiveFiles(Json(kArchiveAudio), id);
    Check(audio.size() == 3, "Archive files: the three VBR MP3 tracks (private, escaping, other formats left out)");
    if (audio.size() == 3) {
        Check(audio[0].title == L"Don\u2019t Start Now \u2728" && audio[0].url == base + L"01%20Don%E2%80%99t%20Start%20Now.mp3" &&
                  audio[1].title == L"Physical" && audio[1].url == base + L"02%20Physical.mp3" && audio[2].title == L"03 Levitating (feat. DaBaby)" &&
                  audio[2].url == base + L"CD%202/03%20Levitating%20%28feat.%20DaBaby%29.mp3",
              "Archive files: track order, titles, every path segment encoded");
    }
    Check(online::ParseArchiveFiles(Json(kArchiveAudio), id, 2).size() == 2, "Archive files: limit");
    const auto mixedFormats = online::ParseArchiveFiles(
        Json(R"({"files":[{"name":"01.mp3","format":"VBR MP3","track":"1","title":"Track One"},
                           {"name":"02.flac","format":"Flac","track":"2","title":"Track Two"},
                           {"name":"track-one.flac","format":"Flac","track":"1","title":"Alternate encoding"}]})"), L"x");
    Check(mixedFormats.size() == 2 && mixedFormats[0].url.ends_with(L"/01.mp3") && mixedFormats[1].url.ends_with(L"/02.flac"),
          "Archive files: keep distinct tracks in different formats and choose the best encoding per track");
    const auto repaired = online::ParseArchiveFiles(
        Json(R"({"files":[{"name":"Beyonc\u00e9.mp3","format":"VBR MP3","title":"Fifth Harmony, Beyonc\u00c3\u00a9, Dua Lipa \u00e2\u20ac\u201c Mix"}]})"), L"x");
    Check(repaired.size() == 1 && repaired[0].title == L"Fifth Harmony, Beyonc\u00E9, Dua Lipa \u2013 Mix" &&
              repaired[0].url == L"https://archive.org/download/x/Beyonc%C3%A9.mp3",
          "Archive files: a title tagged in UTF-8 read as Windows-1252 is repaired (as on archive.org)");
    const auto video = online::ParseArchiveFiles(Json(kArchiveVideo), L"glastonbury-2024-dua-lipa");
    const std::wstring videoBase = L"https://archive.org/download/glastonbury-2024-dua-lipa/Live%20%C3%A0%20Paris/Concert%20%23";
    Check(video.size() == 3 && video[0].url == videoBase + L"1.mp4" && video[1].url == videoBase + L"2.mp4" && video[2].url == videoBase + L"10.mp4" &&
              video[0].title == L"Concert #1" && video[2].title == L"Concert #10",
          "Archive files: an item without audio plays its h.264 videos, in natural order");
    const auto first = [](const char* json) {
        const auto files = online::ParseArchiveFiles(Json(json), L"x");
        return files.size() == 1 ? files[0].url : std::wstring(L"count ") + std::to_wstring(files.size());
    };
    Check(first(R"({"files":[{"name":"a.ogg","format":"Ogg Vorbis"},{"name":"a.flac","format":"Flac"}]})") == L"https://archive.org/download/x/a.flac" &&
              first(R"({"files":[{"name":"b.mp3","format":"128Kbps MP3"},{"name":"b.flac","format":"Flac"}]})") == L"https://archive.org/download/x/b.mp3" &&
              first(R"({"files":[{"name":"a.wav","format":"WAVE"},{"name":"a.m4a","format":"M4A"}]})") == L"https://archive.org/download/x/a.m4a",
          "Archive files: the best format is selected per track");
    Check(online::ParseArchiveFiles(Json(R"({"is_dark":true,"files":[{"name":"a.mp3","format":"VBR MP3"}]})"), L"x").empty() &&
              online::ParseArchiveFiles(Json(R"({"files":[{"name":"a.pdf","format":"Text PDF"}]})"), L"x").empty() &&
              online::ParseArchiveFiles(Json("{}"), L"x").empty() &&
              online::ParseArchiveFiles(Json(R"({"files":[{"name":"a.mp3","format":"VBR MP3"}]})"), L"bad/id").empty(),
          "Archive files: dark items, nothing playable, empty answers and bad identifiers");
}

void TestCatalogRequests() {
    Check(online::PodcastSearchUrl(L"dua lipa \u2728") ==
              L"https://itunes.apple.com/search?media=podcast&entity=podcastEpisode&limit=25&term=dua%20lipa%20%E2%9C%A8",
          "Podcasts: request, UTF-8 escaped");
    Check(online::PodcastSearchUrl(L"x", 0).find(L"&limit=1&") != std::wstring::npos && online::PodcastSearchUrl(L"x", 999).find(L"&limit=200&") != std::wstring::npos,
          "Podcasts: count bounded");
    Check(online::AudiusSearchUrl(L"dua lipa") == L"https://api.audius.co/v1/tracks/search?query=dua%20lipa&limit=25&app_name=MaximusAudio" &&
              online::AudiusSearchUrl(L"\u30C7\u30E5\u30A2\u30FB\u30EA\u30D1").find(L"query=%E3%83%87%E3%83%A5%E3%82%A2%E3%83%BB%E3%83%AA%E3%83%91&") != std::wstring::npos,
          "Audius: search request names the app, Japanese escaped");
    Check(online::AudiusTrendingUrl(30) == L"https://api.audius.co/v1/tracks/trending?limit=30&app_name=MaximusAudio" &&
              online::AudiusTrendingUrl(0).find(L"limit=1&") != std::wstring::npos && online::AudiusTrendingUrl(1000).find(L"limit=100&") != std::wstring::npos,
          "Audius: trending request, count bounded");
    Check(online::AudiusStreamUrl(L"D7KyD") == L"https://api.audius.co/v1/tracks/D7KyD/stream?app_name=MaximusAudio" && online::AudiusStreamUrl(L"").empty() &&
              online::AudiusStreamUrl(L"a/b").empty() && online::AudiusStreamUrl(L"..").empty() && online::AudiusStreamUrl(std::wstring(33, L'a')).empty() &&
              online::AudiusStreamUrl(L"caf\u00E9").empty(),
          "Audius: only track ids make a stream address");
    Check(online::ArchiveSearchUrl(L"dua lipa") ==
              L"https://archive.org/advancedsearch.php?q=%28title%3A%28dua%20lipa%29%20OR%20creator%3A%28dua%20lipa%29%20OR%20subject%3A%28dua%20lipa%29%29"
              L"%20AND%20mediatype%3A%28audio%20OR%20movies%29%20AND%20NOT%20access-restricted-item%3Atrue%20AND%20NOT%20collection%3A%28deemphasize%20OR%20tvarchive%29"
              L"&fl%5B%5D=identifier&fl%5B%5D=title&fl%5B%5D=creator&fl%5B%5D=mediatype&fl%5B%5D=year&sort%5B%5D=downloads%20desc&rows=25&output=json",
          "Archive: query of titles, creators and subjects, audio and video, open items, most downloaded first");
    Check(online::ArchiveSearchUrl(L"AC/DC (live) AND \"x\"").find(L"title%3A%28AC%5C%2FDC%20%5C%28live%5C%29%20and%20%5C%22x%5C%22%29") != std::wstring::npos,
          "Archive: Lucene characters escaped, operators made words");
    Check(online::ArchiveSearchUrl(L"\u062F\u0648\u0627 \u0644\u064A\u0628\u0627").find(L"title%3A%28%D8%AF%D9%88%D8%A7%20%D9%84%D9%8A%D8%A8%D8%A7%29") !=
              std::wstring::npos,
          "Archive: Arabic query escaped");

    Check(online::ArchiveIdentifier(L"https://archive.org/details/dualipadontstartnow_202002") == L"dualipadontstartnow_202002" &&
              online::ArchiveIdentifier(L"https://www.archive.org/details/x-y.z/file.mp3?x#y") == L"x-y.z" &&
              online::ArchiveIdentifier(L"http://archive.org/details/abc") == L"abc" && online::ArchiveIdentifier(L"https://ARCHIVE.ORG/details/abc") == L"abc",
          "Archive: identifier of an item page");
    Check(online::ArchiveIdentifier(L"https://archive.org.evil.com/details/abc").empty() && online::ArchiveIdentifier(L"https://evilarchive.org/details/abc").empty() &&
              online::ArchiveIdentifier(L"https://archive.org/download/abc/x.mp3").empty() && online::ArchiveIdentifier(L"https://archive.org/details/").empty() &&
              online::ArchiveIdentifier(L"https://archive.org/details/.hidden").empty() && online::ArchiveIdentifier(L"ftp://archive.org/details/abc").empty() &&
              online::ArchiveIdentifier(L"https://archive.org/details/caf\u00E9").empty() && online::ArchiveIdentifier(L"https://user:pw@archive.org/details/abc").empty(),
          "Archive: other hosts, paths, schemes, credentials and identifiers are not items");
    Check(online::IsArchiveIdentifier(std::wstring(100, L'a')) && !online::IsArchiveIdentifier(std::wstring(101, L'a')) &&
              online::ArchiveItemUrl(L"a b").empty() && online::ArchiveMetadataUrl(L"x") == L"https://archive.org/metadata/x" &&
              online::ArchiveMetadataUrl(L"../x").empty(),
          "Archive: identifier rules");
    Check(online::IsCatalog(online::Service::Podcasts) && online::IsCatalog(online::Service::Audius) && online::IsCatalog(online::Service::Archive) &&
              !online::IsCatalog(online::Service::YouTube) && !online::IsCatalog(online::Service::None),
          "the three open catalogs");
    Check(online::SearchPageUrl(online::Service::Podcasts, L"dua lipa") == L"https://podcasts.apple.com/us/search?term=dua%20lipa" &&
              online::SearchPageUrl(online::Service::Audius, L"dua lipa") == L"https://audius.co/search/dua%20lipa" &&
              online::SearchPageUrl(online::Service::Audius, L"") == L"https://audius.co/trending" &&
              online::SearchPageUrl(online::Service::Archive, L"dua lipa") == L"https://archive.org/search?query=dua%20lipa",
          "web pages of the catalogs");
}

// Fake network for online::Search and ResolveArchive: answers by address, records what was asked.
std::vector<std::wstring> g_requested;
bool g_offline = false;

HRESULT FakeCatalogs(const net::HttpRequest& request, net::HttpResult& result) {
    g_requested.push_back(request.url);
    if (g_offline) return HRESULT_FROM_WIN32(12007); // ERROR_WINHTTP_NAME_NOT_RESOLVED
    const std::wstring& url = request.url;
    result = {};
    result.status = 200;
    if (url.starts_with(L"https://itunes.apple.com/search?")) {
        result.body = url.ends_with(L"&term=no-hits") ? R"({"resultCount":0,"results":[]})" : kPodcastEpisodes;
    }
    else if (url.starts_with(L"https://api.audius.co/v1/tracks/search?query=refused")) {
        result.status = 400;
        result.body = R"({"message":"Invalid app_name"})";
    } else if (url.starts_with(L"https://api.audius.co/v1/tracks/search?query=serviceerror")) result.body = R"({"error":"service unavailable"})";
    else if (url.starts_with(L"https://api.audius.co/v1/tracks/search?query=badshape")) result.body = R"({"unexpected":[]})";
    else if (url.starts_with(L"https://api.audius.co/v1/tracks/search?query=no-hits")) result.body = R"({"data":[]})";
    else if (url.starts_with(L"https://api.audius.co/v1/tracks/search?")) result.body = kAudiusTracks;
    else if (url.starts_with(L"https://api.audius.co/v1/tracks/trending?")) result.body = kAudiusTrending;
    else if (url.starts_with(L"https://archive.org/advancedsearch.php?q=%28title%3A%28panne")) {
        result.status = 503;
        result.body = "<html>Service Unavailable</html>";
    } else if (url.starts_with(L"https://archive.org/advancedsearch.php?")) result.body = kArchiveSearch;
    else if (url == L"https://archive.org/metadata/dualipadontstartnow_202002") result.body = kArchiveAudio;
    else if (url == L"https://archive.org/metadata/glastonbury-2024-dua-lipa") result.body = kArchiveVideo;
    else if (url == L"https://archive.org/metadata/empty-item") result.body = "{}";
    else return HRESULT_FROM_WIN32(12029); // ERROR_WINHTTP_CANNOT_CONNECT
    return S_OK;
}

void TestCatalogSearch() {
    using online::Service;
    const auto kind = online::TwitchKind::Channels;
    net::SetTransport(FakeCatalogs);
    std::vector<online::SearchResult> results;
    std::wstring error;

    // "dua lipa" typed with a no-break space and a zero-width space: the cleaned query is what is asked.
    Check(online::Search(Service::Podcasts, kind, L" dua\u00A0lipa\u200B ", false, results, error) == S_OK && results.size() == 4 &&
              g_requested.size() == 1 && g_requested.back().ends_with(L"&term=dua%20lipa"),
          "Search Podcasts \"dua lipa\": cleaned query, no key needed even without the keyless setting");
    Check(results.size() == 4 && results[3].title == L"Beyonc\u00E9 & Dua Lipa: duet", "Search Podcasts: results in NFC");
    Check(online::Search(Service::Podcasts, kind, L"DUA LIPA", false, results, error) == S_OK && results.size() == 4 && g_requested.size() == 1,
          "Search Podcasts: the same query in capitals comes from the cache");
    Check(online::Search(Service::Podcasts, kind, L"\u200B \u3000", false, results, error) == S_OK && results.empty() && g_requested.size() == 1,
          "Search Podcasts: nothing to list without a query, nothing asked");
    Check(online::Search(Service::Podcasts, kind, L"no-hits", false, results, error) == S_OK && results.empty() && error.empty(),
          "Search Podcasts: a valid empty result is not an error");

    Check(online::Search(Service::Audius, kind, L"dua lipa", false, results, error) == S_OK && results.size() == 3 &&
              g_requested.back() == L"https://api.audius.co/v1/tracks/search?query=dua%20lipa&limit=25&app_name=MaximusAudio",
          "Search Audius \"dua lipa\"");
    Check(online::Search(Service::Audius, kind, L"", false, results, error) == S_OK && results.size() == 1 &&
              g_requested.back().starts_with(L"https://api.audius.co/v1/tracks/trending?") && results[0].author == L"\uFF21\uFF52\uFF54\uFF49\uFF53\uFF54",
          "Search Audius without a query lists the trending tracks");
    const size_t asked = g_requested.size();
    Check(online::Search(Service::Audius, kind, L"refused", false, results, error) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) && results.empty() &&
              error == L"Invalid app_name" && g_requested.size() == asked + 1,
          "Search Audius: the service's error message");
    Check(online::Search(Service::Audius, kind, L"serviceerror", false, results, error) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) && results.empty() &&
              error == L"service unavailable",
          "Search Audius: an error object in HTTP 200 is reported");
    Check(online::Search(Service::Audius, kind, L"badshape", false, results, error) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) && results.empty() &&
              error == maximus_studio::Tr(L"Invalid service response"),
          "Search Audius: an invalid response shape is distinguished from no results");
    Check(online::Search(Service::Audius, kind, L"no-hits", false, results, error) == S_OK && results.empty() && error.empty(),
          "Search Audius: a valid empty result is not an error");

    Check(online::Search(Service::Archive, kind, L"dua lipa", false, results, error) == S_OK && results.size() == 4 &&
              g_requested.back().starts_with(L"https://archive.org/advancedsearch.php?q=%28title%3A%28dua%20lipa%29"),
          "Search Internet Archive \"dua lipa\"");
    Check(results.size() == 4 && results[0].id == L"dualipadontstartnow_202002" && results[1].id == L"glastonbury-2024-dua-lipa",
          "Search Internet Archive: items named after the words keep the download order");
    Check(online::Search(Service::Archive, kind, L"MAVI", false, results, error) == S_OK && results.size() == 4 &&
              results[0].id == L"ibrahim-tatlises-1990" && results[1].id == L"dualipadontstartnow_202002" && results[2].id == L"glastonbury-2024-dua-lipa" &&
              results[3].id == L"no-title-item",
          "Search Internet Archive: an item whose title has every word comes first, the others keep their order");
    Check(online::Search(Service::Archive, kind, L"Glastonbury bbc", false, results, error) == S_OK && results.size() == 4 &&
              results[0].id == L"glastonbury-2024-dua-lipa",
          "Search Internet Archive: words found in the title and the creator");
    Check(online::Search(Service::Archive, kind, L"panne", false, results, error) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) && results.empty() &&
              error == L"HTTP 503",
          "Search Internet Archive: an unavailable service gives its status");
    g_offline = true;
    const HRESULT offline = online::Search(Service::Archive, kind, L"\u062F\u0648\u0627 \u0644\u064A\u0628\u0627", false, results, error);
    Check(FAILED(offline) && online::IsConnectionFailure(offline) && results.empty(), "Search Internet Archive: no network is a connection failure");
    g_offline = false;
    Check(online::Search(Service::Archive, kind, L"\u062F\u0648\u0627 \u0644\u064A\u0628\u0627", false, results, error) == S_OK && results.size() == 4,
          "Search Internet Archive: a failure is not cached, the next try asks again");

    media::Playlist playlist;
    Check(online::ResolveArchive(L"dualipadontstartnow_202002", playlist, error) == S_OK && playlist.entries.size() == 3 &&
              playlist.entries[0].title == L"Don\u2019t Start Now \u2728",
          "Archive item: its tracks become a playlist");
    Check(online::ResolveArchive(L"glastonbury-2024-dua-lipa", playlist, error) == S_OK && playlist.entries.size() == 3, "Archive item: video item");
    Check(online::ResolveArchive(L"empty-item", playlist, error) == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && playlist.entries.empty(),
          "Archive item: nothing playable");
    const size_t before = g_requested.size();
    Check(online::ResolveArchive(L"../etc", playlist, error) == E_INVALIDARG && g_requested.size() == before, "Archive item: a bad identifier is not asked");
    Check(online::ResolveArchive(L"unknown-host-item", playlist, error) == HRESULT_FROM_WIN32(12029), "Archive item: connection error");
    net::SetTransport(nullptr);
}

// Minimal HTTP server on the loopback interface, to exercise the HTTP layer without the Internet.
class LocalServer {
public:
    using Route = std::function<std::string(const std::string& head)>;

    explicit LocalServer(Route route) : route_(std::move(route)) {
        WSADATA data{};
        WSAStartup(MAKEWORD(2, 2), &data);
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int size = sizeof(address);
        ok_ = listener_ != INVALID_SOCKET && bind(listener_, reinterpret_cast<sockaddr*>(&address), size) == 0 && listen(listener_, 8) == 0 &&
              getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) == 0;
        port_ = ntohs(address.sin_port);
        if (ok_) thread_ = std::thread([this] { Serve(); });
    }
    ~LocalServer() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        if (listener_ != INVALID_SOCKET) closesocket(listener_);
        WSACleanup();
    }
    bool ok() const { return ok_; }
    std::wstring Url(const wchar_t* path) const { return L"http://127.0.0.1:" + std::to_wstring(port_) + path; }
    // Sandboxes may deny sockets altogether, even towards the loopback interface.
    bool Reachable() const {
        const SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (probe == INVALID_SOCKET) return false;
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        to.sin_port = htons(port_);
        const bool connected = connect(probe, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0;
        closesocket(probe);
        return connected;
    }
    std::string LastHead() {
        std::lock_guard guard(lock_);
        return heads_.empty() ? std::string() : heads_.back();
    }

private:
    void Serve() {
        while (!stop_) {
            // Polling instead of a blocking accept: the listener is only closed once this thread is done with it.
            fd_set ready{};
            FD_SET(listener_, &ready);
            const timeval wait{0, 20000};
            const int pending = select(0, &ready, nullptr, nullptr, &wait);
            if (pending == SOCKET_ERROR) Sleep(10);
            if (pending != 1) continue;
            const SOCKET client = accept(listener_, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            const DWORD limit = 3000;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&limit), sizeof(limit));
            std::string head;
            char buffer[2048];
            while (head.find("\r\n\r\n") == std::string::npos) {
                const int got = recv(client, buffer, sizeof(buffer), 0);
                if (got <= 0) break;
                head.append(buffer, static_cast<size_t>(got));
            }
            if (!head.empty()) {
                {
                    std::lock_guard guard(lock_);
                    heads_.push_back(head);
                }
                const std::string reply = route_(head);
                send(client, reply.data(), static_cast<int>(reply.size()), 0);
                shutdown(client, SD_SEND);
            }
            closesocket(client);
        }
    }

    Route route_;
    SOCKET listener_ = INVALID_SOCKET;
    unsigned short port_ = 0;
    bool ok_ = false;
    std::atomic<bool> stop_ = false;
    std::thread thread_;
    std::mutex lock_;
    std::vector<std::string> heads_;
};

std::string Reply(const std::string& status, const std::string& body, const std::string& extra = {}) {
    return "HTTP/1.1 " + status + "\r\n" + extra + "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

bool Has(const std::string& head, const std::string& line) { return head.find("\r\n" + line + "\r\n") != std::string::npos; }

std::string HostOf(const std::string& head) {
    const size_t start = head.find("\r\nHost: ");
    if (start == std::string::npos) return {};
    const size_t from = start + 8;
    return head.substr(from, head.find("\r\n", from) - from);
}

bool TestHttpLayer() {
    LocalServer server([](const std::string& head) {
        if (head.starts_with("GET /moved ")) return Reply("302 Found", {}, "Location: http://" + HostOf(head) + "/page\r\n");
        if (head.starts_with("GET /json ")) return Reply("200 OK", "{\"title\":\"Cut \\ud83d\",\"list\":[1]}", "Content-Type: application/json\r\n");
        if (head.starts_with("GET /page ")) return Reply("200 OK", "<html>page</html>", "Content-Type: text/html\r\n");
        return Reply("404 Not Found", "{\"message\":\"unknown\"}");
    });
    if (!server.ok() || !server.Reachable()) {
        std::fprintf(stderr, "SKIPPED: the HTTP layer checks need a connection to the loopback interface, which this environment denies\n");
        return false;
    }
    const auto get = [&](const wchar_t* path, const std::wstring& accept, const std::wstring& headers, bool redirects, net::HttpResult& result) {
        net::HttpRequest request;
        request.url = server.Url(path);
        request.accept = accept;
        request.headers = headers;
        request.redirects = redirects;
        request.direct = true;
        return net::HttpSend(request, result);
    };
    net::HttpResult plain;
    Check(get(L"/page", L"", L"", false, plain) == S_OK && plain.status == 200 && plain.body == "<html>page</html>", "HTTP: plain request");
    const std::string head = server.LastHead();
    Check(Has(head, "Accept: application/json, */*") && head.find("User-Agent: MaximusAudio/") != std::string::npos, "HTTP: default Accept and user agent");

    net::HttpResult page;
    Check(get(L"/page", L"text/html,application/xhtml+xml;q=0.9,*/*;q=0.8", L"", false, page) == S_OK && page.status == 200 &&
              Has(server.LastHead(), "Accept: text/html,application/xhtml+xml;q=0.9,*/*;q=0.8") && server.LastHead().find("application/json") == std::string::npos,
          "HTTP: the Accept header can be chosen");

    net::HttpResult withHeaders;
    Check(get(L"/page", L"", L"Accept-Language: en-US,en;q=0.9\r\nOrigin: https://example.org\r\nReferer: https://example.org/\r\n", false, withHeaders) == S_OK &&
              withHeaders.status == 200 && Has(server.LastHead(), "Accept-Language: en-US,en;q=0.9") && Has(server.LastHead(), "Origin: https://example.org") &&
              Has(server.LastHead(), "Referer: https://example.org/") && Has(server.LastHead(), "Accept: application/json, */*"),
          "HTTP: extra headers are sent after Accept");

    net::HttpResult moved;
    Check(get(L"/moved", L"", L"", false, moved) == S_OK && moved.status == 200 && moved.body == "<html>page</html>", "HTTP: redirects are followed");
    net::HttpResult authenticated;
    Check(get(L"/moved", L"", L"Client-Id: x\r\n", false, authenticated) == S_OK && authenticated.status == 302,
          "HTTP: a request with its own headers does not follow redirects");
    net::HttpResult followed;
    Check(get(L"/moved", L"", L"Origin: https://example.org\r\n", true, followed) == S_OK && followed.status == 200 && followed.body == "<html>page</html>",
          "HTTP: redirects followed for headers without credential");

    net::HttpResult json;
    Check(get(L"/json", L"", L"", false, json) == S_OK && json.status == 200, "HTTP: JSON answer");
    net::JsonValue value;
    Check(!net::ParseJson(json.body, value) && net::ParseJson(json.body, value, true) && value.String(L"title") == L"Cut \uFFFD",
          "HTTP: answer with a lone surrogate is read by the tolerant parser");

    net::HttpResult missing;
    Check(get(L"/nothing", L"", L"", false, missing) == S_OK && missing.status == 404 && missing.body.find("unknown") != std::string::npos,
          "HTTP: error status and body reach the caller");
    return true;
}

} // namespace

int main() {
    TestSoundCloud();
    TestSoundCloudClient();
    TestTwitch();
    TestTolerantJson();
    TestTypedSearch();
    TestUnicodeText();
    TestSearchWithoutNetwork();
    TestCatalogParsers();
    TestCatalogRequests();
    TestCatalogSearch();
    const bool http = TestHttpLayer();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[OK Search] Parsers, request builders, browsing, tolerant JSON, Unicode text, open catalogs (\"dua lipa\") and search-as-you-type verified%s.\n",
                http ? ", with the HTTP layer" : " (HTTP layer checks skipped)");
    return 0;
}
