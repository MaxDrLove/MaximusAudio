// Online services for the Player page: YouTube, SoundCloud and Twitch (official embedded players, search through the
// user's API keys or the sites' own endpoints) plus the open catalogs searched by OpenCatalogs.cpp. The file holds:
// link recognition, the HTML page and JavaScript bridge that host an embedded player in WebView2, the search URL
// builders and JSON result parsers, the DPAPI-protected API key store, and the blocking Search entry point.
// Threading: everything here is plain data in and out. Search and the token helpers perform blocking WinHTTP calls,
// so they must run on a worker thread, never the UI thread. The caches and tokens are guarded by mutexes because
// several searches can run at once. See OnlineServices.h for the compliance notes and the full contracts.
#include "OnlineServices.h"

#include "MediaLinks.h"
#include "OpenCatalogs.h"
#include "StudioCore.h"
#include "UnicodeText.h"

#include <wincrypt.h>
#include <dpapi.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>

namespace maximus_studio::online {
namespace {

constexpr auto npos = std::wstring_view::npos;
// Registry key under HKEY_CURRENT_USER that holds the encrypted API keys (see Protect and ReadSecret).
constexpr wchar_t kServicesKey[] = L"Software\\MaximusAudio\\Services";

// ---- Link parsing helpers ----

// ASCII-only lower-casing: enough for host names and ids, and independent of the locale.
std::wstring Lower(std::wstring_view text) {
    std::wstring out(text);
    for (auto& c : out) if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
    return out;
}

// True if host is the domain or one of its subdomains. The character before the suffix must be a dot, so a host that
// merely ends with the same letters (a look-alike domain) does not match.
bool HostIs(const std::wstring& host, std::wstring_view domain) {
    return host == domain || (host.size() > domain.size() && host.compare(host.size() - domain.size(), domain.size(), domain) == 0 &&
                              host[host.size() - domain.size() - 1] == L'.');
}

// True if text is not empty and made only of ASCII letters, digits and the characters listed in extra. Ids are checked
// this strictly because they are later placed in URLs and in the generated page.
bool IdChars(std::wstring_view text, std::wstring_view extra) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [&](wchar_t c) {
        return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || extra.find(c) != npos;
    });
}

// Shapes of the identifiers: a YouTube video id is exactly 11 characters, a playlist id 2 to 64 (letters, digits,
// underscore, hyphen), a Twitch login at most 25 (letters, digits, underscore).
bool IsYouTubeVideoId(std::wstring_view id) { return id.size() == 11 && IdChars(id, L"_-"); }
bool IsYouTubeListId(std::wstring_view id) { return id.size() >= 2 && id.size() <= 64 && IdChars(id, L"_-"); }
bool IsTwitchLogin(std::wstring_view id) { return id.size() <= 25 && IdChars(id, L"_"); }

// Value of a hexadecimal digit, or -1 if c is not one.
int HexValue(wchar_t c) {
    return c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : c >= L'A' && c <= L'F' ? c - L'A' + 10 : -1;
}

// Decodes a URL component: percent escapes become bytes, a plus becomes a space, and the resulting UTF-8 is converted
// back to UTF-16. A malformed escape is kept as plain text.
std::wstring Decode(std::wstring_view text) {
    std::string bytes;
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c == L'%' && i + 2 < text.size() && HexValue(text[i + 1]) >= 0 && HexValue(text[i + 2]) >= 0) {
            bytes += static_cast<char>(HexValue(text[i + 1]) * 16 + HexValue(text[i + 2]));
            i += 2;
        } else if (c == L'+') {
            bytes += ' ';
        } else {
            // A surrogate pair is converted whole: each half alone would become U+FFFD.
            const size_t length = c >= 0xD800 && c <= 0xDBFF && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF ? 2 : 1;
            bytes += net::WideToUtf8(text.substr(i, length));
            i += length - 1;
        }
    }
    return net::Utf8ToWide(bytes);
}

// A link cut into the parts the recognizer needs: host, decoded path segments (empty ones dropped) and the raw query.
struct Url {
    std::wstring host;
    std::vector<std::wstring> path;
    std::wstring query;
};

// Splits an absolute URL into host, path segments and query. The fragment is discarded; a link with no path or query
// leaves both empty.
Url Split(std::wstring_view url) {
    Url out;
    out.host = media::LinkHost(url);
    const size_t start = url.find(L"://");
    if (start == npos) return out;
    std::wstring_view rest = url.substr(start + 3);
    if (const size_t hash = rest.find(L'#'); hash != npos) rest = rest.substr(0, hash);
    const size_t slash = rest.find_first_of(L"/?");
    if (slash == npos) return out;
    rest = rest.substr(slash);
    if (const size_t question = rest.find(L'?'); question != npos) {
        out.query = rest.substr(question + 1);
        rest = rest.substr(0, question);
    }
    for (size_t at = 0; at < rest.size();) {
        const size_t next = rest.find(L'/', at);
        const std::wstring_view part = rest.substr(at, (next == npos ? rest.size() : next) - at);
        if (!part.empty()) out.path.push_back(Decode(part));
        at = next == npos ? rest.size() : next + 1;
    }
    return out;
}

// Percent-decoded value of the first query parameter called name; empty if it is absent or has no value.
std::wstring Param(const std::wstring& query, std::wstring_view name) {
    for (size_t at = 0; at <= query.size();) {
        const size_t next = query.find(L'&', at);
        const std::wstring_view pair = std::wstring_view(query).substr(at, (next == npos ? query.size() : next) - at);
        const size_t equal = pair.find(L'=');
        if (pair.substr(0, equal) == name) return equal == npos ? std::wstring() : Decode(pair.substr(equal + 1));
        if (next == npos) break;
        at = next + 1;
    }
    return {};
}

// Seconds as the offset text the Twitch player expects for a video, for example 1h2m3s.
std::wstring TwitchTime(int seconds) {
    return std::to_wstring(seconds / 3600) + L"h" + std::to_wstring(seconds / 60 % 60) + L"m" + std::to_wstring(seconds % 60) + L"s";
}

// A number as JSON text with three decimals. NaN and infinity are not valid JSON, so they are sent as zero.
std::wstring Number(double value) {
    if (!std::isfinite(value)) value = 0.0;
    wchar_t text[32]{};
    swprintf_s(text, L"%.3f", value);
    return text;
}

std::wstring FormatDuration(double seconds) { return media::FormatTime(seconds); }

// The list of an answer: json itself if it is an array, otherwise its member called key. Null if neither is an array
// (the services do not agree on whether they wrap their lists).
const net::JsonValue* Array(const net::JsonValue& json, std::wstring_view key) {
    if (json.kind == net::JsonValue::Kind::Array) return &json;
    const net::JsonValue* found = json.kind == net::JsonValue::Kind::Object ? json.Find(key) : nullptr;
    return found && found->kind == net::JsonValue::Kind::Array ? found : nullptr;
}

// ---- Embedded player scripts ----

// JavaScript bridge shared by every embedded page. send() posts a state message to the host (chrome.webview), refusing
// to let a late buffering report override an error or an unconfirmed state. A 25 second watchdog reports unconfirmed
// if the player never reports anything. Host commands (play, pause, seek, volume 0..100, next, previous) are routed to
// the api object that each service script fills in, and load() injects the service's own script.
constexpr char kBridge[] = R"js(
let failed=false,unconfirmed=false;
const watchdog=setTimeout(()=>{unconfirmed=true;send({state:'unconfirmed'});},25000);
const send=o=>{if((failed&&o.state!=='playing')||(unconfirmed&&o.state==='buffering'))return;
if(o.state!=='buffering'&&o.state!=='unconfirmed'){clearTimeout(watchdog);unconfirmed=false;}failed=o.state==='error';
try{chrome.webview.postMessage(JSON.stringify(Object.assign({type:'state'},o)));}catch(e){}};
let api=null;
chrome.webview.addEventListener('message',e=>{const m=e.data||{};if(!api)return;try{switch(m.cmd){
case 'play':api.play();break;case 'pause':api.pause();break;case 'seek':api.seek(+m.value||0);break;
case 'volume':api.volume(Math.max(0,Math.min(100,+m.value||0)));break;case 'next':api.next();break;case 'previous':api.previous();break;}}catch(x){}});
function load(src,ok){const s=document.createElement('script');s.src=src;s.onload=ok;s.onerror=()=>send({state:'error',error:'network'});document.head.appendChild(s);}
)js";

// YouTube IFrame API player. VIDEO, LIST, START and VOLUME are constants that EmbedPage puts in front of this script.
// The API state codes (-1 to 5) are mapped to bridge states; title, position and duration are reported every second.
constexpr char kYouTube[] = R"js(
let yt=null,last='buffering';
function report(state){if(state)last=state;if(last==='error'||!yt||!yt.getVideoData)return;const d=yt.getVideoData()||{};
send({state:last,title:d.title||'',author:d.author||'',position:yt.getCurrentTime()||0,duration:yt.getDuration()||0});}
window.onYouTubeIframeAPIReady=()=>{const vars={autoplay:1,playsinline:1,rel:0,origin:location.origin};
if(START>0)vars.start=START;if(LIST){vars.list=LIST;vars.listType='playlist';}
yt=new YT.Player('p',{width:'100%',height:'100%',videoId:VIDEO||undefined,playerVars:vars,events:{
onReady:e=>{e.target.setVolume(VOLUME);e.target.playVideo();report('ready');},
onStateChange:e=>report({'-1':'ready','0':'ended','1':'playing','2':'paused','3':'buffering','5':'ready'}[String(e.data)]||last),
onError:e=>{last='error';send({state:'error',error:'youtube-'+e.data});}}});
api={play:()=>yt.playVideo(),pause:()=>yt.pauseVideo(),seek:s=>yt.seekTo(s,true),volume:v=>{yt.unMute();yt.setVolume(v);},
next:()=>yt.nextVideo(),previous:()=>yt.previousVideo()};};
setInterval(()=>report(),1000);
load('https://www.youtube.com/iframe_api');
)js";

// SoundCloud Widget API player inside an iframe. PAGE and VOLUME come from EmbedPage. The widget counts in
// milliseconds, converted here to seconds. After a FINISH event it waits 1.5 seconds and reports playing instead of
// ended if the widget moved on by itself to the next track of a set.
constexpr char kSoundCloud[] = R"js(
const f=document.createElement('iframe');f.id='p';f.allow='autoplay; encrypted-media';
f.src='https://w.soundcloud.com/player/?url='+encodeURIComponent(PAGE)+'&auto_play=true&visual=true&show_comments=false&hide_related=true';
document.getElementById('p').replaceWith(f);
let w=null,info={title:'',author:'',duration:0},pos=0,state='buffering';
function report(){send({state:state,title:info.title,author:info.author,position:pos,duration:info.duration});}
load('https://w.soundcloud.com/player/api.js',()=>{w=SC.Widget(f);const E=SC.Widget.Events;
const sound=()=>w.getCurrentSound(s=>{if(s)info={title:s.title||'',author:(s.user&&s.user.username)||'',duration:(s.duration||0)/1000};report();});
w.bind(E.READY,()=>{w.setVolume(VOLUME);w.play();state='ready';sound();});
w.bind(E.PLAY,()=>{state='playing';sound();});
w.bind(E.PAUSE,()=>{state='paused';report();});
w.bind(E.FINISH,()=>setTimeout(()=>w.isPaused(p=>{state=p?'ended':'playing';report();}),1500));
w.bind(E.PLAY_PROGRESS,e=>{pos=(e.currentPosition||0)/1000;});
w.bind(E.ERROR,()=>{state='error';send({state:'error',error:'soundcloud'});});
api={play:()=>w.play(),pause:()=>w.pause(),seek:s=>w.seekTo(s*1000),volume:v=>w.setVolume(v),next:()=>w.next(),previous:()=>w.prev()};});
setInterval(report,1000);
)js";

// Twitch embed player for a live channel or a video. TITLE, OPTIONS (channel or video, optional start time) and VOLUME
// come from EmbedPage. The Twitch volume runs from 0 to 1, so the bridge value 0..100 is divided by 100; there is no
// next or previous.
constexpr char kTwitch[] = R"js(
load('https://player.twitch.tv/js/embed/v1.js',()=>{
const p=new Twitch.Player('p',Object.assign({width:'100%',height:'100%',parent:[location.hostname],autoplay:true,muted:false},OPTIONS));
const T=Twitch.Player;let state='buffering';
const report=()=>send({state:state,title:TITLE,author:'Twitch',position:p.getCurrentTime()||0,duration:p.getDuration()||0});
p.addEventListener(T.READY,()=>{p.setMuted(false);p.setVolume(VOLUME/100);state='ready';report();});
p.addEventListener(T.PLAYING,()=>{state='playing';report();});
p.addEventListener(T.PAUSE,()=>{state='paused';report();});
p.addEventListener(T.ENDED,()=>{state='ended';report();});
p.addEventListener(T.OFFLINE,()=>{state='offline';report();});
p.addEventListener(T.ONLINE,()=>{if(state==='offline'){state='buffering';report();}});
api={play:()=>p.play(),pause:()=>p.pause(),seek:s=>p.seek(s),volume:v=>{p.setMuted(false);p.setVolume(v/100);},next:()=>{},previous:()=>{}};
setInterval(report,1000);});
)js";

// Twitch clips use the clip embed iframe, which has no scripting interface: all commands are no-ops and only ready or
// error is reported.
constexpr char kClip[] = R"js(
const f=document.createElement('iframe');f.id='p';f.allow='autoplay; fullscreen';f.allowFullscreen=true;
f.src='https://clips.twitch.tv/embed?clip='+encodeURIComponent(CLIP)+'&parent='+location.hostname+'&autoplay=true&muted=false';
f.onload=()=>send({state:'ready',title:CLIP,author:'Twitch'});
f.onerror=()=>send({state:'error',error:'network'});
document.getElementById('p').replaceWith(f);
api={play:()=>{},pause:()=>{},seek:()=>{},volume:()=>{},next:()=>{},previous:()=>{}};
)js";

} // namespace

// ---- Service links and start times ----

// Brand name for display (not translated; the caller translates the generic Podcasts label). Empty for no service.
const wchar_t* ServiceName(Service service) {
    switch (service) {
    case Service::YouTube: return L"YouTube";
    case Service::SoundCloud: return L"SoundCloud";
    case Service::Twitch: return L"Twitch";
    case Service::Podcasts: return L"Podcasts";
    case Service::Audius: return L"Audius";
    case Service::Archive: return L"Internet Archive";
    default: return L"";
    }
}

// Start offset of a link: plain seconds, or groups such as 1h2m3s. Capped at 359999 seconds (99:59:59); any malformed
// text gives 0.
int ParseStartTime(std::wstring_view value) {
    if (value.empty() || value.size() > 16) return 0;
    if (std::all_of(value.begin(), value.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; })) {
        int seconds = 0; // clamped at each digit so "?t=99999999999" cannot overflow
        for (const wchar_t c : value) seconds = std::min(seconds * 10 + (c - L'0'), 359999);
        return seconds;
    }
    long long total = 0, number = 0; // "359999h359999h" must not wrap around
    bool digits = false;
    for (const wchar_t c : value) {
        if (c >= L'0' && c <= L'9') {
            number = number * 10 + (c - L'0');
            digits = true;
            if (number > 359999) return 0;
            continue;
        }
        if (!digits) return 0;
        switch (c) {
        case L'h': case L'H': total += number * 3600; break;
        case L'm': case L'M': total += number * 60; break;
        case L's': case L'S': total += number; break;
        default: return 0;
        }
        number = 0;
        digits = false;
    }
    if (digits) return 0;
    return static_cast<int>(std::min<long long>(total, 359999));
}

// Recognizes a YouTube, SoundCloud or Twitch link and rebuilds a canonical page URL from the validated id, never from
// the raw text. Pages that carry no media (home, search, settings, reserved names) give service None.
ServiceLink ParseServiceLink(std::wstring_view raw) {
    ServiceLink link;
    const std::wstring url = media::NormalizeLink(raw);
    if (!media::IsWebLink(url)) return link;
    const Url parts = Split(url);
    const std::wstring& host = parts.host;
    const auto& path = parts.path;
    const std::wstring first = path.empty() ? std::wstring() : Lower(path[0]);

    // YouTube: youtu.be/id, watch?v=id, shorts, embed, live, v or e followed by the id, and playlist?list=id. A video
    // keeps a valid list so the playlist goes on after it; a bare list becomes a playlist link.
    if (HostIs(host, L"youtube.com") || HostIs(host, L"youtube-nocookie.com") || host == L"youtu.be") {
        std::wstring video, list = Param(parts.query, L"list");
        if (host == L"youtu.be") video = path.empty() ? L"" : path[0];
        else if (first == L"watch") video = Param(parts.query, L"v");
        else if (path.size() >= 2 && (first == L"shorts" || first == L"embed" || first == L"live" || first == L"v" || first == L"e"))
            video = path[1];
        else if (first != L"playlist") return link;
        if (video == L"videoseries") video.clear();
        int start = ParseStartTime(Param(parts.query, L"t"));
        if (!start) start = ParseStartTime(Param(parts.query, L"start"));
        if (!IsYouTubeListId(list)) list.clear();
        if (IsYouTubeVideoId(video)) {
            link = {Service::YouTube, Content::Video, video, list, start,
                    L"https://www.youtube.com/watch?v=" + video + (list.empty() ? L"" : L"&list=" + list)};
        } else if (!list.empty()) {
            link = {Service::YouTube, Content::Playlist, list, list, 0, L"https://www.youtube.com/playlist?list=" + list};
        }
        return link;
    }

    // Twitch: clips (clips.twitch.tv, embed?clip=), the player.twitch.tv embed (channel or video), videos/number, a
    // channel page, and channel/clip/slug.
    if (HostIs(host, L"twitch.tv")) {
        if (host == L"clips.twitch.tv") {
            if (!path.empty() && path[0] != L"embed" && IdChars(path[0], L"_-") && path[0].size() <= 100)
                link = {Service::Twitch, Content::Clip, path[0], L"", 0, L"https://clips.twitch.tv/" + path[0]};
            else if (const std::wstring clip = Param(parts.query, L"clip"); IdChars(clip, L"_-") && clip.size() <= 100)
                link = {Service::Twitch, Content::Clip, clip, L"", 0, L"https://clips.twitch.tv/" + clip};
            return link;
        }
        if (host == L"player.twitch.tv") {
            if (const std::wstring channel = Lower(Param(parts.query, L"channel")); IsTwitchLogin(channel))
                return {Service::Twitch, Content::Channel, channel, L"", 0, L"https://www.twitch.tv/" + channel};
            std::wstring video = Param(parts.query, L"video");
            if (!video.empty() && (video[0] == L'v' || video[0] == L'V')) video.erase(0, 1);
            if (IdChars(video, L"") && video.size() <= 20 && std::all_of(video.begin(), video.end(), iswdigit))
                return {Service::Twitch, Content::Vod, video, L"", ParseStartTime(Param(parts.query, L"time")),
                        L"https://www.twitch.tv/videos/" + video};
            return link;
        }
        if (path.empty()) return link;
        if (first == L"videos") {
            if (path.size() >= 2 && path[1].size() <= 20 && std::all_of(path[1].begin(), path[1].end(), iswdigit) && !path[1].empty())
                link = {Service::Twitch, Content::Vod, path[1], L"", ParseStartTime(Param(parts.query, L"t")),
                        L"https://www.twitch.tv/videos/" + path[1]};
            return link;
        }
        // First path words of twitch.tv that are site pages, not channel names.
        static constexpr std::wstring_view reserved[] = {
            L"directory", L"search", L"settings", L"downloads", L"jobs", L"turbo", L"subscriptions", L"inventory", L"wallet",
            L"friends", L"messages", L"login", L"signup", L"p", L"store", L"prime", L"products", L"drops", L"payments",
            L"broadcast", L"moderator", L"popout", L"embed", L"privacy", L"legal", L"team", L"user", L"dashboard"};
        if (!IsTwitchLogin(first) || std::find(std::begin(reserved), std::end(reserved), first) != std::end(reserved)) return link;
        if (path.size() >= 3 && Lower(path[1]) == L"clip" && IdChars(path[2], L"_-") && path[2].size() <= 100)
            return {Service::Twitch, Content::Clip, path[2], L"", 0, L"https://clips.twitch.tv/" + path[2]};
        return {Service::Twitch, Content::Channel, first, L"", 0, L"https://www.twitch.tv/" + first};
    }

    // SoundCloud: short links (on.soundcloud.com, snd.sc) are kept as given; the API form needs api.soundcloud.com
    // with tracks or playlists and a number; otherwise the page is artist, artist/track or artist/sets/name (at most
    // three segments).
    if (HostIs(host, L"soundcloud.com") || host == L"snd.sc") {
        if (host == L"on.soundcloud.com" || host == L"snd.sc") {
            if (path.empty() || !IdChars(path[0], L"_-")) return link;
            const std::wstring page = L"https://" + host + L"/" + path[0];
            return {Service::SoundCloud, Content::Track, page, L"", 0, page};
        }
        if (host == L"api.soundcloud.com") {
            if (path.size() >= 2 && (first == L"tracks" || first == L"playlists") &&
                std::all_of(path[1].begin(), path[1].end(), iswdigit) && !path[1].empty()) {
                const std::wstring page = L"https://api.soundcloud.com/" + first + L"/" + path[1];
                return {Service::SoundCloud, first == L"tracks" ? Content::Track : Content::Playlist, page, L"", 0, page};
            }
            return link;
        }
        // First path words of soundcloud.com that are site pages, not artist names.
        static constexpr std::wstring_view reserved[] = {
            L"search", L"discover", L"feed", L"stream", L"you", L"upload", L"settings", L"messages", L"notifications",
            L"pages", L"terms-of-use", L"charts", L"signin", L"logout", L"mobile", L"jobs", L"imprint", L"pro", L"artists",
            L"popular", L"tags", L"people", L"connect"};
        if (path.empty() || !IdChars(path[0], L"_-") ||
            std::find(std::begin(reserved), std::end(reserved), first) != std::end(reserved))
            return link;
        std::wstring page = L"https://soundcloud.com";
        const size_t depth = std::min<size_t>(path.size(), 3);
        for (size_t i = 0; i < depth; ++i) {
            if (!IdChars(path[i], L"_-")) return link;
            page += L"/" + path[i];
        }
        Content content = Content::Channel;
        if (path.size() >= 3 && Lower(path[1]) == L"sets") content = Content::Playlist;
        else if (path.size() >= 2) {
            // Second segments that are listings of an artist, not a track.
            static constexpr std::wstring_view lists[] = {L"tracks", L"albums", L"sets", L"reposts", L"likes", L"popular-tracks",
                                                          L"followers", L"following", L"comments", L"spotlight"};
            content = std::find(std::begin(lists), std::end(lists), Lower(path[1])) != std::end(lists) ? Content::Channel
                                                                                                         : Content::Track;
        }
        return {Service::SoundCloud, content, page, L"", 0, page};
    }
    return link;
}

// Quotes text as a JSON string that is also safe inside a script element: control characters, angle brackets,
// ampersand, apostrophe and the Unicode line and paragraph separators are written as unicode escapes with four hex digits.
std::wstring JsonQuote(std::wstring_view text) {
    std::wstring out = L"\"";
    for (const wchar_t c : text) {
        switch (c) {
        case L'"': out += L"\\\""; break;
        case L'\\': out += L"\\\\"; break;
        case L'\n': out += L"\\n"; break;
        case L'\r': out += L"\\r"; break;
        case L'\t': out += L"\\t"; break;
        default:
            if (c < 0x20 || c == L'<' || c == L'>' || c == L'&' || c == L'\'' || c == 0x2028 || c == 0x2029) {
                wchar_t escaped[8]{};
                swprintf_s(escaped, L"\\u%04x", static_cast<unsigned>(c));
                out += escaped;
            } else {
                out += c;
            }
        }
    }
    return out + L"\"";
}

// ---- Embedded player page ----

// Builds the HTML of the embedded player: a fixed head, then the shared bridge, the constants of this link (every
// value goes through JsonQuote or is a clamped number) and the script of the service. Empty if the service has no
// embedded player. The volume is clamped to 0..100.
std::string EmbedPage(const ServiceLink& link, int volume) {
    volume = std::clamp(volume, 0, 100);
    std::wstring constants = L"const VOLUME=" + std::to_wstring(volume) + L";\n";
    const char* script = nullptr;
    switch (link.service) {
    case Service::YouTube:
        constants += L"const VIDEO=" + JsonQuote(link.content == Content::Video ? link.id : L"") + L";\nconst LIST=" +
                     JsonQuote(link.list) + L";\nconst START=" + std::to_wstring(std::max(link.start, 0)) + L";\n";
        script = kYouTube;
        break;
    case Service::SoundCloud:
        constants += L"const PAGE=" + JsonQuote(link.id) + L";\n";
        script = kSoundCloud;
        break;
    case Service::Twitch:
        if (link.content == Content::Clip) {
            constants += L"const CLIP=" + JsonQuote(link.id) + L";\n";
            script = kClip;
        } else {
            const bool vod = link.content == Content::Vod;
            constants += L"const TITLE=" + JsonQuote(vod ? L"" : link.id) + L";\nconst OPTIONS={" +
                         (vod ? L"video:" + JsonQuote(L"v" + link.id) : L"channel:" + JsonQuote(link.id)) +
                         (vod && link.start > 0 ? L",time:" + JsonQuote(TwitchTime(link.start)) : L"") + L"};\n";
            script = kTwitch;
        }
        break;
    default:
        return {};
    }
    std::string page =
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"referrer\" content=\"strict-origin-when-cross-origin\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<style>html,body{margin:0;height:100%;overflow:hidden;background:#000}"
        "#p,iframe{width:100%;height:100%;border:0;display:block}</style></head>"
        "<body><div id=\"p\"></div><script>\n";
    page += kBridge;
    page += net::WideToUtf8(constants);
    page += script;
    page += "</script></body></html>";
    return page;
}

// Minimum player size demanded by the terms of each service, in CSS pixels; zero when there is none.
Viewport MinimumViewport(Service service) {
    switch (service) {
    case Service::YouTube: return {200, 200};
    case Service::Twitch: return {400, 300};
    default: return {};
    }
}

// True if the player may stay in the studio panel: the panel reaches the service minimum, and a video service (YouTube
// or Twitch) is not kept playing while the page that shows its picture is hidden.
bool FitsPanel(Service service, Viewport panel, bool pageVisible) {
    const Viewport minimum = MinimumViewport(service);
    if (panel.width < minimum.width || panel.height < minimum.height) return false;
    return pageVisible || (service != Service::YouTube && service != Service::Twitch);
}

// Size of the small overlay window: 16:9, at least 480 x 270 and never below the service minimum. The width formula
// rounds height * 16 / 9 to the nearest integer.
Viewport CompactViewport(Service service) {
    const Viewport minimum = MinimumViewport(service);
    const int height = std::max(270, minimum.height);
    return {std::max({480, minimum.width, (height * 16 + 8) / 9}), height};
}

// Reads a state message posted by the bridge script. Returns false for anything else. Position and duration are
// accepted only if finite, positive and below 1e7 seconds; otherwise they become 0 (unknown).
bool ParseWebState(std::wstring_view json, WebState& state) {
    net::JsonValue value;
    if (!net::ParseJson(net::WideToUtf8(json), value) || value.kind != net::JsonValue::Kind::Object || value.String(L"type") != L"state")
        return false;
    state = WebState{};
    state.state = value.String(L"state");
    state.title = value.String(L"title");
    state.author = value.String(L"author");
    state.error = value.String(L"error");
    const auto seconds = [&](const wchar_t* key) {
        const double number = value.Number(key);
        return std::isfinite(number) && number > 0.0 && number < 1e7 ? number : 0.0;
    };
    state.position = seconds(L"position");
    state.duration = seconds(L"duration");
    return !state.state.empty();
}

// JSON command for the bridge script: the command name and one numeric value (seek seconds, volume 0..100).
std::wstring WebCommand(std::wstring_view command, double value) {
    return L"{\"cmd\":" + JsonQuote(command) + L",\"value\":" + Number(value) + L"}";
}

std::wstring SearchPageUrl(Service service, std::wstring_view query) {
    const std::wstring q = net::UrlEncode(query);
    switch (service) {
    case Service::YouTube: return L"https://www.youtube.com/results?search_query=" + q;
    case Service::SoundCloud: return L"https://soundcloud.com/search?q=" + q;
    case Service::Twitch: return L"https://www.twitch.tv/search?term=" + q;
    case Service::Podcasts: return L"https://podcasts.apple.com/us/search?term=" + q;
    case Service::Audius: return q.empty() ? L"https://audius.co/trending" : L"https://audius.co/search/" + q;
    case Service::Archive: return L"https://archive.org/search?query=" + q;
    default: return {};
    }
}

std::wstring YouTubeSearchUrl(std::wstring_view query, std::wstring_view key, int count) {
    // videoEmbeddable/videoSyndicated: only videos whose owner allows playback outside youtube.com.
    return L"https://www.googleapis.com/youtube/v3/search?part=snippet&type=video&videoEmbeddable=true&videoSyndicated=true"
           L"&maxResults=" + std::to_wstring(std::clamp(count, 1, 50)) + L"&q=" + net::UrlEncode(query) + L"&key=" +
           net::UrlEncode(key);
}

std::wstring SoundCloudSearchUrl(std::wstring_view query, int count) {
    return L"https://api.soundcloud.com/tracks?access=playable&linked_partitioning=true&limit=" +
           std::to_wstring(std::clamp(count, 1, 200)) + L"&q=" + net::UrlEncode(query);
}

std::wstring TwitchChannelsUrl(std::wstring_view query, int count) {
    return L"https://api.twitch.tv/helix/search/channels?first=" + std::to_wstring(std::clamp(count, 1, 100)) + L"&query=" +
           net::UrlEncode(query);
}

std::wstring TwitchClipsUrl(std::wstring_view broadcasterId, int count) {
    return L"https://api.twitch.tv/helix/clips?first=" + std::to_wstring(std::clamp(count, 1, 100)) + L"&broadcaster_id=" +
           net::UrlEncode(broadcasterId);
}

std::wstring TwitchVideosUrl(std::wstring_view userId, int count) {
    return L"https://api.twitch.tv/helix/videos?first=" + std::to_wstring(std::clamp(count, 1, 100)) + L"&user_id=" +
           net::UrlEncode(userId);
}

std::wstring DecodeEntities(std::wstring_view text) { return text::DecodeEntities(text, true); }

std::vector<SearchResult> ParseYouTubeSearch(const net::JsonValue& json) {
    std::vector<SearchResult> results;
    const net::JsonValue* items = Array(json, L"items");
    if (!items) return results;
    for (const auto& item : items->items) {
        const net::JsonValue* id = item.Find(L"id");
        const net::JsonValue* snippet = item.Find(L"snippet");
        if (!id || !snippet) continue;
        const std::wstring video = id->String(L"videoId");
        if (!IsYouTubeVideoId(video)) continue;
        SearchResult result;
        result.title = DecodeEntities(snippet->String(L"title"));
        result.author = DecodeEntities(snippet->String(L"channelTitle"));
        result.url = L"https://www.youtube.com/watch?v=" + video;
        result.live = snippet->String(L"liveBroadcastContent") == L"live";
        results.push_back(std::move(result));
    }
    return results;
}

std::vector<SearchResult> ParseSoundCloudTracks(const net::JsonValue& json) {
    std::vector<SearchResult> results;
    const net::JsonValue* items = Array(json, L"collection");
    if (!items) return results;
    for (const auto& entry : items->items) {
        // Trending charts wrap each track: {"track":{...},"score":...}.
        const net::JsonValue* wrapped = entry.Find(L"track");
        const net::JsonValue& item = wrapped && wrapped->kind == net::JsonValue::Kind::Object ? *wrapped : entry;
        const std::wstring access = item.String(L"access");
        if (access == L"blocked" || item.String(L"policy") == L"BLOCK" || (item.Find(L"streamable") && !item.Bool(L"streamable", true)))
            continue;
        SearchResult result;
        result.url = item.String(L"permalink_url");
        if (!media::IsWebLink(result.url) || ParseServiceLink(result.url).service != Service::SoundCloud) continue;
        result.title = item.String(L"title");
        if (const net::JsonValue* user = item.Find(L"user")) result.author = user->String(L"username");
        result.duration = std::max(0.0, item.Number(L"duration") / 1000.0);
        result.detail = FormatDuration(result.duration);
        results.push_back(std::move(result));
    }
    return results;
}

std::vector<SearchResult> ParseTwitchChannels(const net::JsonValue& json) {
    std::vector<SearchResult> results;
    const net::JsonValue* items = Array(json, L"data");
    if (!items) return results;
    for (const auto& item : items->items) {
        const std::wstring login = Lower(item.String(L"broadcaster_login"));
        if (!IsTwitchLogin(login)) continue;
        SearchResult result;
        result.title = item.String(L"display_name");
        if (result.title.empty()) result.title = login;
        result.author = item.String(L"title");
        result.detail = item.String(L"game_name");
        result.url = L"https://www.twitch.tv/" + login;
        result.id = item.String(L"id");
        result.live = item.Bool(L"is_live");
        results.push_back(std::move(result));
    }
    std::stable_partition(results.begin(), results.end(), [](const SearchResult& r) { return r.live; });
    return results;
}

std::vector<SearchResult> ParseTwitchClips(const net::JsonValue& json) {
    std::vector<SearchResult> results;
    const net::JsonValue* items = Array(json, L"data");
    if (!items) return results;
    for (const auto& item : items->items) {
        SearchResult result;
        result.url = item.String(L"url");
        if (!media::IsWebLink(result.url) || ParseServiceLink(result.url).content != Content::Clip) continue;
        result.title = item.String(L"title");
        result.author = item.String(L"broadcaster_name");
        result.duration = std::max(0.0, item.Number(L"duration"));
        result.detail = FormatDuration(result.duration);
        result.id = item.String(L"id");
        results.push_back(std::move(result));
    }
    return results;
}

std::vector<SearchResult> ParseTwitchVideos(const net::JsonValue& json) {
    std::vector<SearchResult> results;
    const net::JsonValue* items = Array(json, L"data");
    if (!items) return results;
    for (const auto& item : items->items) {
        SearchResult result;
        result.url = item.String(L"url");
        if (!media::IsWebLink(result.url) || ParseServiceLink(result.url).content != Content::Vod) continue;
        result.title = item.String(L"title");
        result.author = item.String(L"user_name");
        result.duration = ParseTwitchDuration(item.String(L"duration"));
        result.detail = FormatDuration(result.duration);
        result.id = item.String(L"id");
        results.push_back(std::move(result));
    }
    return results;
}

double ParseTwitchDuration(std::wstring_view text) { return ParseStartTime(text); }

std::wstring ServiceError(const net::JsonValue& json) {
    if (json.kind != net::JsonValue::Kind::Object) return {};
    if (const net::JsonValue* error = json.Find(L"error"); error && error->kind == net::JsonValue::Kind::Object) {
        if (std::wstring message = error->String(L"message"); !message.empty()) return DecodeEntities(message);
    }
    for (const wchar_t* key : {L"message", L"error_description", L"error"})
        if (std::wstring message = json.String(key); !message.empty()) return message;
    if (const net::JsonValue* errors = Array(json, L"errors"); errors && !errors->items.empty()) // GraphQL
        return errors->items.front().String(L"message");
    return {};
}

namespace {

constexpr wchar_t kYouTubeWebClient[] = L"2.20250101.00.00";

// YouTube text: {"simpleText":"..."} or {"runs":[{"text":"..."}, ...]}.
std::wstring RunsText(const net::JsonValue* value) {
    if (!value) return {};
    if (std::wstring text = value->String(L"simpleText"); !text.empty()) return text;
    std::wstring text;
    if (const net::JsonValue* runs = value->kind == net::JsonValue::Kind::Object ? Array(*value, L"runs") : nullptr)
        for (const auto& run : runs->items) text += run.String(L"text");
    return text;
}

double ClockSeconds(std::wstring_view text) {
    double total = 0.0;
    int parts = 0;
    for (size_t at = 0;; ++parts) {
        const size_t colon = text.find(L':', at);
        const std::wstring_view part = text.substr(at, (colon == npos ? text.size() : colon) - at);
        if (part.empty() || part.size() > 4 || parts > 2 ||
            !std::all_of(part.begin(), part.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; }))
            return 0.0;
        const int value = std::stoi(std::wstring(part));
        if (parts > 0 && value >= 60) return 0.0;
        total = total * 60.0 + value;
        if (colon == npos) return total;
        at = colon + 1;
    }
}

bool YouTubeWebLive(const net::JsonValue& video) {
    if (const net::JsonValue* badges = Array(video, L"badges"))
        for (const auto& badge : badges->items)
            if (const net::JsonValue* renderer = badge.Find(L"metadataBadgeRenderer"))
                if (renderer->String(L"style") == L"BADGE_STYLE_TYPE_LIVE_NOW") return true;
    if (const net::JsonValue* overlays = Array(video, L"thumbnailOverlays"))
        for (const auto& overlay : overlays->items)
            if (const net::JsonValue* status = overlay.Find(L"thumbnailOverlayTimeStatusRenderer"))
                if (status->String(L"style") == L"LIVE") return true;
    return false;
}

void FindVideoRenderers(const net::JsonValue& node, std::vector<const net::JsonValue*>& found) {
    if (node.kind == net::JsonValue::Kind::Array) {
        for (const auto& item : node.items) FindVideoRenderers(item, found);
    } else if (node.kind == net::JsonValue::Kind::Object) {
        for (const auto& [key, value] : node.members) {
            if (key == L"videoRenderer" && value.kind == net::JsonValue::Kind::Object) found.push_back(&value);
            else FindVideoRenderers(value, found);
        }
    }
}

const net::JsonValue* Path(const net::JsonValue& json, std::initializer_list<std::wstring_view> keys) {
    const net::JsonValue* node = &json;
    for (const std::wstring_view key : keys)
        if (!(node = node->Find(key))) return nullptr;
    return node;
}

bool AsciiIdChar(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }

} // namespace

std::string YouTubeWebSearchBody(std::wstring_view query) {
    // params "EgIQAQ==" is the results page "Videos" filter (no channels, playlists or Shorts shelf).
    return net::WideToUtf8(L"{\"context\":{\"client\":{\"clientName\":\"WEB\",\"clientVersion\":\"" + std::wstring(kYouTubeWebClient) +
                           L"\"}},\"query\":" + JsonQuote(query) + L",\"params\":\"EgIQAQ%3D%3D\"}");
}

std::vector<SearchResult> ParseYouTubeWebSearch(const net::JsonValue& json, size_t limit) {
    std::vector<const net::JsonValue*> videos;
    FindVideoRenderers(json, videos);
    std::vector<SearchResult> results;
    for (const net::JsonValue* video : videos) {
        if (results.size() >= limit) break;
        const std::wstring id = video->String(L"videoId");
        if (!IsYouTubeVideoId(id) || video->Find(L"upcomingEventData")) continue; // upcoming premiere or live stream
        SearchResult result;
        result.url = L"https://www.youtube.com/watch?v=" + id;
        if (std::any_of(results.begin(), results.end(), [&](const SearchResult& r) { return r.url == result.url; })) continue;
        result.title = RunsText(video->Find(L"title"));
        for (const wchar_t* key : {L"longBylineText", L"ownerText", L"shortBylineText"})
            if (result.author.empty()) result.author = RunsText(video->Find(key));
        result.live = YouTubeWebLive(*video);
        if (!result.live) result.duration = ClockSeconds(RunsText(video->Find(L"lengthText")));
        if (result.duration > 0.0) result.detail = FormatDuration(result.duration);
        results.push_back(std::move(result));
    }
    return results;
}

std::vector<std::wstring> SoundCloudScripts(std::string_view html) {
    static constexpr std::string_view prefix = "https://a-v2.sndcdn.com/assets/";
    std::vector<std::wstring> scripts;
    for (size_t at = html.find(prefix); at != std::string_view::npos; at = html.find(prefix, at + prefix.size())) {
        size_t end = at + prefix.size();
        while (end < html.size() && (AsciiIdChar(html[end]) || html[end] == '-' || html[end] == '_' || html[end] == '.')) ++end;
        const std::string_view url = html.substr(at, end - at);
        if (url.size() <= prefix.size() + 3 || url.substr(url.size() - 3) != ".js") continue;
        std::wstring script = net::Utf8ToWide(url);
        if (std::find(scripts.begin(), scripts.end(), script) == scripts.end()) scripts.push_back(std::move(script));
    }
    return scripts;
}

std::wstring WebClientId(std::string_view text) {
    for (const std::string_view name : {std::string_view("client_id"), std::string_view("clientId")}) {
        for (size_t at = text.find(name); at != std::string_view::npos; at = text.find(name, at + 1)) {
            if (at > 0 && (AsciiIdChar(text[at - 1]) || text[at - 1] == '_')) continue;
            size_t i = at + name.size();
            if (i < text.size() && (text[i] == '"' || text[i] == '\'')) ++i;
            while (i < text.size() && text[i] == ' ') ++i;
            if (i >= text.size() || (text[i] != ':' && text[i] != '=')) continue;
            ++i;
            while (i < text.size() && text[i] == ' ') ++i;
            if (i >= text.size() || text[i] != '"') continue;
            const size_t start = ++i;
            while (i < text.size() && AsciiIdChar(text[i])) ++i;
            if (i < text.size() && text[i] == '"' && i - start >= 20 && i - start <= 64)
                return net::Utf8ToWide(text.substr(start, i - start));
        }
    }
    return {};
}

std::wstring HydrationClientId(std::string_view html) {
    static constexpr std::string_view marker = "\"apiClient\"";
    for (size_t at = html.find(marker); at != std::string_view::npos; at = html.find(marker, at + marker.size())) {
        const std::string_view tail = html.substr(at + marker.size(), 200);
        const size_t key = tail.find("\"id\"");
        if (key == std::string_view::npos) continue;
        size_t i = key + 4;
        while (i < tail.size() && tail[i] == ' ') ++i;
        if (i >= tail.size() || tail[i] != ':') continue;
        ++i;
        while (i < tail.size() && tail[i] == ' ') ++i;
        if (i >= tail.size() || tail[i] != '"') continue;
        const size_t start = ++i;
        while (i < tail.size() && AsciiIdChar(tail[i])) ++i;
        if (i < tail.size() && tail[i] == '"' && i - start >= 20 && i - start <= 64)
            return net::Utf8ToWide(tail.substr(start, i - start));
    }
    return {};
}

std::wstring SoundCloudWebSearchUrl(std::wstring_view query, std::wstring_view clientId, int count) {
    return L"https://api-v2.soundcloud.com/search/tracks?q=" + net::UrlEncode(query) + L"&limit=" +
           std::to_wstring(std::clamp(count, 1, 200)) + L"&client_id=" + net::UrlEncode(clientId);
}

std::wstring SoundCloudTrendingUrl(std::wstring_view clientId, int count) {
    // Chart "trending" of every genre (not "top").
    return L"https://api-v2.soundcloud.com/charts?kind=trending&genre=soundcloud%3Agenres%3Aall-music&limit=" +
           std::to_wstring(std::clamp(count, 1, 50)) + L"&client_id=" + net::UrlEncode(clientId);
}

std::string TwitchTopLiveQuery(int count) {
    return net::WideToUtf8(L"{\"query\":" +
                           JsonQuote(L"query{streams(first:" + std::to_wstring(std::clamp(count, 1, 100)) +
                                     L"){edges{node{id title viewersCount broadcaster{login displayName} game{name}}}}}") +
                           L"}");
}

std::vector<SearchResult> ParseTwitchTopLive(const net::JsonValue& json) {
    std::vector<SearchResult> results;
    const net::JsonValue* edges = Path(json, {L"data", L"streams", L"edges"});
    if (!edges || edges->kind != net::JsonValue::Kind::Array) return results;
    for (const auto& edge : edges->items) {
        const net::JsonValue* node = edge.Find(L"node");
        const net::JsonValue* broadcaster = node ? node->Find(L"broadcaster") : nullptr;
        if (!broadcaster) continue;
        const std::wstring login = Lower(broadcaster->String(L"login"));
        if (!IsTwitchLogin(login)) continue;
        SearchResult result;
        result.title = broadcaster->String(L"displayName");
        if (result.title.empty()) result.title = login;
        result.author = node->String(L"title");
        if (const net::JsonValue* game = node->Find(L"game")) result.detail = game->String(L"name");
        result.url = L"https://www.twitch.tv/" + login;
        result.live = true;
        results.push_back(std::move(result));
    }
    return results;
}

bool IsConnectionFailure(HRESULT hr) {
    // WinHTTP errors 12001..12199: timeout, name resolution, connection refused or reset, TLS handshake...
    const DWORD code = HRESULT_CODE(hr);
    return FAILED(hr) && HRESULT_FACILITY(hr) == FACILITY_WIN32 && code > 12000 && code < 12200;
}

TypedAction ClassifyTyped(std::wstring_view text, std::wstring& query) {
    query = text::CleanQuery(text);
    if (query.empty()) return TypedAction::Browse;
    if (text::Graphemes(query) >= 2 || text::IsIdeographic(text::FirstCodePoint(query))) return TypedAction::Search;
    return TypedAction::Wait;
}

std::string TwitchWebQuery(TwitchKind kind, std::wstring_view value, int count) {
    const std::wstring first = std::to_wstring(std::clamp(count, 1, 100));
    std::wstring query;
    switch (kind) {
    case TwitchKind::Clips:
        query = L"query($id:ID!){user(id:$id){clips(first:" + first +
                L",criteria:{period:ALL_TIME,sort:VIEWS_DESC}){edges{node{slug title durationSeconds broadcaster{displayName}}}}}}";
        break;
    case TwitchKind::Videos:
        query = L"query($id:ID!){user(id:$id){videos(first:" + first +
                L",sort:TIME){edges{node{id title lengthSeconds owner{displayName}}}}}}";
        break;
    default:
        query = L"query($q:String!){searchFor(userQuery:$q,platform:\"web\",options:{targets:[{index:CHANNEL,limit:" + first +
                L"}]}){channels{items{id login displayName broadcastSettings{title} stream{game{name}}}}}}";
    }
    return net::WideToUtf8(L"{\"query\":" + JsonQuote(query) + L",\"variables\":{\"" +
                           (kind == TwitchKind::Channels ? L"q" : L"id") + L"\":" + JsonQuote(value) + L"}}");
}

std::vector<SearchResult> ParseTwitchWeb(const net::JsonValue& json, TwitchKind kind) {
    std::vector<SearchResult> results;
    if (kind == TwitchKind::Channels) {
        const net::JsonValue* items = Path(json, {L"data", L"searchFor", L"channels", L"items"});
        if (!items || items->kind != net::JsonValue::Kind::Array) return results;
        for (const auto& item : items->items) {
            const std::wstring login = Lower(item.String(L"login"));
            if (!IsTwitchLogin(login)) continue;
            SearchResult result;
            result.title = item.String(L"displayName");
            if (result.title.empty()) result.title = login;
            if (const net::JsonValue* settings = item.Find(L"broadcastSettings")) result.author = settings->String(L"title");
            if (const net::JsonValue* stream = item.Find(L"stream"); stream && stream->kind == net::JsonValue::Kind::Object) {
                result.live = true;
                if (const net::JsonValue* game = stream->Find(L"game")) result.detail = game->String(L"name");
            }
            result.url = L"https://www.twitch.tv/" + login;
            result.id = item.String(L"id");
            results.push_back(std::move(result));
        }
        std::stable_partition(results.begin(), results.end(), [](const SearchResult& r) { return r.live; });
        return results;
    }
    const bool clips = kind == TwitchKind::Clips;
    const net::JsonValue* edges = Path(json, {L"data", L"user", clips ? L"clips" : L"videos", L"edges"});
    if (!edges || edges->kind != net::JsonValue::Kind::Array) return results;
    for (const auto& edge : edges->items) {
        const net::JsonValue* node = edge.Find(L"node");
        if (!node) continue;
        SearchResult result;
        result.id = node->String(clips ? L"slug" : L"id");
        result.url = (clips ? L"https://clips.twitch.tv/" : L"https://www.twitch.tv/videos/") + result.id;
        const ServiceLink link = ParseServiceLink(result.url);
        if (link.content != (clips ? Content::Clip : Content::Vod) || link.id != result.id) continue;
        result.title = node->String(L"title");
        if (const net::JsonValue* owner = node->Find(clips ? L"broadcaster" : L"owner")) result.author = owner->String(L"displayName");
        result.duration = std::max(0.0, node->Number(clips ? L"durationSeconds" : L"lengthSeconds"));
        result.detail = FormatDuration(result.duration);
        results.push_back(std::move(result));
    }
    return results;
}

bool SearchCache::Find(const std::wstring& key, std::vector<SearchResult>& results, Clock::time_point now) {
    std::lock_guard guard(lock_);
    const auto found = std::find_if(items_.begin(), items_.end(), [&](const Item& item) { return item.key == key; });
    if (found == items_.end()) return false;
    if (now - found->stored >= kLifetime) {
        items_.erase(found);
        return false;
    }
    results = found->results;
    return true;
}

void SearchCache::Store(const std::wstring& key, std::vector<SearchResult> results, Clock::time_point now) {
    std::lock_guard guard(lock_);
    items_.erase(std::remove_if(items_.begin(), items_.end(),
                                [&](const Item& item) { return item.key == key || now - item.stored >= kLifetime; }),
                 items_.end());
    if (items_.size() >= kCapacity) items_.erase(items_.begin());
    items_.push_back({key, std::move(results), now});
}

std::vector<BYTE> Protect(std::wstring_view secret) {
    if (secret.empty()) return {};
    DATA_BLOB input{static_cast<DWORD>(secret.size() * sizeof(wchar_t)), reinterpret_cast<BYTE*>(const_cast<wchar_t*>(secret.data()))};
    DATA_BLOB output{};
    if (!CryptProtectData(&input, L"Maximus Audio", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)) return {};
    std::vector<BYTE> data(output.pbData, output.pbData + output.cbData);
    LocalFree(output.pbData);
    return data;
}

std::wstring Unprotect(const std::vector<BYTE>& data) {
    if (data.empty() || data.size() > MAXDWORD) return {};
    DATA_BLOB input{static_cast<DWORD>(data.size()), const_cast<BYTE*>(data.data())};
    DATA_BLOB output{};
    if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)) return {};
    std::wstring secret(reinterpret_cast<const wchar_t*>(output.pbData), output.cbData / sizeof(wchar_t));
    SecureZeroMemory(output.pbData, output.cbData);
    LocalFree(output.pbData);
    return secret;
}

std::wstring ReadSecret(const wchar_t* name) {
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kServicesKey, name, RRF_RT_REG_BINARY, nullptr, nullptr, &size) != ERROR_SUCCESS || !size ||
        size > 64 * 1024)
        return {};
    std::vector<BYTE> data(size);
    if (RegGetValueW(HKEY_CURRENT_USER, kServicesKey, name, RRF_RT_REG_BINARY, nullptr, data.data(), &size) != ERROR_SUCCESS)
        return {};
    data.resize(size);
    return Unprotect(data);
}

LSTATUS WriteSecret(const wchar_t* name, std::wstring_view value) {
    while (!value.empty() && iswspace(value.front())) value.remove_prefix(1);
    while (!value.empty() && iswspace(value.back())) value.remove_suffix(1);
    if (value.empty()) {
        const LSTATUS status = RegDeleteKeyValueW(HKEY_CURRENT_USER, kServicesKey, name);
        return status == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : status;
    }
    const std::vector<BYTE> data = Protect(value);
    if (data.empty()) return ERROR_ENCRYPTION_FAILED;
    return RegSetKeyValueW(HKEY_CURRENT_USER, kServicesKey, name, REG_BINARY, data.data(), static_cast<DWORD>(data.size()));
}

namespace {

struct AppToken {
    std::wstring client, value;
    std::chrono::steady_clock::time_point expiry;
};
std::mutex g_tokenLock;
AppToken g_tokens[2];

std::string Base64(std::string_view bytes) {
    DWORD size = 0;
    const auto* data = reinterpret_cast<const BYTE*>(bytes.data());
    if (!CryptBinaryToStringA(data, static_cast<DWORD>(bytes.size()), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &size))
        return {};
    std::string text(size, '\0');
    if (!CryptBinaryToStringA(data, static_cast<DWORD>(bytes.size()), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, text.data(), &size))
        return {};
    text.resize(size);
    return text;
}

HRESULT Fetch(const net::HttpRequest& request, net::JsonValue& json, DWORD& status, std::wstring& error) {
    net::HttpResult response;
    const HRESULT hr = net::HttpSend(request, response);
    status = response.status;
    if (FAILED(hr)) return hr;
    const bool parsed = net::ParseJson(response.body, json, true);
    if (response.status / 100 != 2) {
        error = parsed ? ServiceError(json) : std::wstring();
        if (error.empty()) error = L"HTTP " + std::to_wstring(response.status);
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    return parsed ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}

HRESULT AppAccessToken(Service service, const std::wstring& client, const std::wstring& secret, bool renew, std::wstring& token,
                       std::wstring& error) {
    AppToken& cached = g_tokens[service == Service::Twitch ? 1 : 0];
    {
        std::lock_guard guard(g_tokenLock);
        if (!renew && cached.client == client && !cached.value.empty() && std::chrono::steady_clock::now() < cached.expiry) {
            token = cached.value;
            return S_OK;
        }
    }
    net::HttpRequest request;
    request.method = L"POST";
    request.headers = L"Content-Type: application/x-www-form-urlencoded\r\n";
    if (service == Service::Twitch) {
        request.url = L"https://id.twitch.tv/oauth2/token";
        request.body = net::FormBody({{L"client_id", client}, {L"client_secret", secret}, {L"grant_type", L"client_credentials"}});
    } else {
        request.url = L"https://secure.soundcloud.com/oauth/token";
        request.headers += L"Authorization: Basic " + net::Utf8ToWide(Base64(net::WideToUtf8(client + L":" + secret))) + L"\r\n";
        request.body = net::FormBody({{L"grant_type", L"client_credentials"}});
    }
    net::JsonValue json;
    DWORD status = 0;
    if (const HRESULT hr = Fetch(request, json, status, error); FAILED(hr)) return hr;
    token = json.String(L"access_token");
    if (token.empty()) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    const double lifetime = std::clamp(json.Number(L"expires_in", 3600.0), 60.0, 30.0 * 86400.0);
    std::lock_guard guard(g_tokenLock);
    cached = {client, token, std::chrono::steady_clock::now() + std::chrono::seconds(static_cast<long long>(lifetime) - 30)};
    return S_OK;
}

SearchCache g_cache;

void ExactChannelFirst(std::vector<SearchResult>& channels, std::wstring_view query) {
    // Twitch ranks live channels first: move the exact-name channel to the front.
    const std::wstring wanted = text::Lower(query);
    std::stable_partition(channels.begin(), channels.end(), [&](const SearchResult& r) {
        return text::Lower(r.title) == wanted || r.url == L"https://www.twitch.tv/" + Lower(query);
    });
}

HRESULT ApiSearch(Service service, TwitchKind kind, std::wstring_view query, const std::wstring& key, const std::wstring& client,
                  const std::wstring& secret, std::vector<SearchResult>& results, std::wstring& error) {
    net::JsonValue json;
    DWORD status = 0;
    HRESULT hr = S_OK;
    if (service == Service::YouTube) {
        net::HttpRequest request;
        request.url = YouTubeSearchUrl(query, key);
        if (FAILED(hr = Fetch(request, json, status, error))) return hr;
        results = ParseYouTubeSearch(json);
        return S_OK;
    }
    const bool twitch = service == Service::Twitch;
    const auto call = [&](const std::wstring& url, net::JsonValue& out) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            std::wstring token;
            if (FAILED(hr = AppAccessToken(service, client, secret, attempt > 0, token, error))) return hr;
            net::HttpRequest request;
            request.url = url;
            request.headers = twitch ? L"Client-Id: " + client + L"\r\nAuthorization: Bearer " + token + L"\r\n"
                                     : L"Authorization: OAuth " + token + L"\r\n";
            error.clear();
            hr = Fetch(request, out, status, error);
            if (status != 401) return hr; // 401: token revoked or expired, renew once
        }
        return hr;
    };
    if (!twitch) {
        if (FAILED(call(SoundCloudSearchUrl(query), json))) return hr;
        results = ParseSoundCloudTracks(json);
        return S_OK;
    }
    if (FAILED(call(TwitchChannelsUrl(query), json))) return hr;
    results = ParseTwitchChannels(json);
    ExactChannelFirst(results, query);
    if (kind == TwitchKind::Channels || results.empty()) {
        if (kind != TwitchKind::Channels) results.clear();
        return S_OK;
    }
    const std::wstring id = results.front().id;
    net::JsonValue list;
    if (FAILED(call(kind == TwitchKind::Clips ? TwitchClipsUrl(id) : TwitchVideosUrl(id), list))) return hr;
    results = kind == TwitchKind::Clips ? ParseTwitchClips(list) : ParseTwitchVideos(list);
    return S_OK;
}

std::mutex g_webLock;
std::wstring g_webClients[2];

// A page or script of the service's website; `script`: JavaScript instead of HTML.
HRESULT FetchPage(const std::wstring& url, bool script, std::string& body, std::wstring& error) {
    net::HttpRequest request;
    request.url = url;
    request.accept = script ? L"*/*" : L"text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8";
    request.maxBytes = 8u << 20;
    net::HttpResult response;
    if (const HRESULT hr = net::HttpSend(request, response); FAILED(hr)) return hr;
    if (response.status / 100 != 2) {
        error = L"HTTP " + std::to_wstring(response.status);
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    body = std::move(response.body);
    return S_OK;
}

// Headers of the website's own requests (no cookie, no credential): the endpoints answer pages of their own site.
void AddWebHeaders(net::HttpRequest& request, Service service) {
    const std::wstring site = service == Service::Twitch ? L"https://www.twitch.tv" : L"https://soundcloud.com";
    request.headers += L"Accept-Language: en-US,en;q=0.9\r\nOrigin: " + site + L"\r\nReferer: " + site + L"/\r\n";
}

// Client id of the service's web page, kept in memory until the service rejects it.
HRESULT WebClient(Service service, bool renew, std::wstring& client, std::wstring& error) {
    const bool twitch = service == Service::Twitch;
    std::wstring& cached = g_webClients[twitch ? 1 : 0];
    {
        std::lock_guard guard(g_webLock);
        if (!renew && !cached.empty()) {
            client = cached;
            return S_OK;
        }
    }
    std::string page;
    const HRESULT reached = FetchPage(twitch ? L"https://www.twitch.tv/" : L"https://soundcloud.com/", false, page, error);
    client.clear();
    if (SUCCEEDED(reached)) {
        if (!twitch) client = HydrationClientId(page);
        if (client.empty()) client = WebClientId(page);
        if (client.empty() && !twitch) {
            // SoundCloud: in one of the app scripts, usually the last one on the page.
            const std::vector<std::wstring> scripts = SoundCloudScripts(page);
            for (auto script = scripts.rbegin(); script != scripts.rend() && client.empty(); ++script) {
                std::string code;
                if (SUCCEEDED(FetchPage(*script, true, code, error))) client = WebClientId(code);
            }
        }
    }
    if (client.empty() && twitch) client = kTwitchWebClientId;
    if (client.empty()) {
        if (FAILED(reached)) return reached;
        error = Tr(L"No client ID found on the website");
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }
    error.clear();
    std::lock_guard guard(g_webLock);
    cached = client;
    return S_OK;
}

HRESULT WebSearch(Service service, TwitchKind kind, std::wstring_view query, std::vector<SearchResult>& results, std::wstring& error) {
    net::JsonValue json;
    DWORD status = 0;
    HRESULT hr = S_OK;
    if (service == Service::YouTube) {
        net::HttpRequest request;
        request.method = L"POST";
        request.url = L"https://www.youtube.com/youtubei/v1/search?prettyPrint=false";
        request.headers = L"Content-Type: application/json\r\n";
        request.body = YouTubeWebSearchBody(query);
        request.maxBytes = 8u << 20;
        if (FAILED(hr = Fetch(request, json, status, error))) return hr;
        results = ParseYouTubeWebSearch(json);
        return S_OK;
    }
    const bool twitch = service == Service::Twitch;
    const auto call = [&](const auto& build, net::JsonValue& out) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            std::wstring client;
            if (FAILED(hr = WebClient(service, attempt > 0, client, error))) return hr;
            error.clear();
            hr = Fetch(build(client), out, status, error);
            // Stale or rejected client id (Twitch: 400 "Client-ID invalid"): renew once.
            if (status != 401 && status != 403 && !(twitch && status == 400)) return hr;
        }
        return hr;
    };
    if (!twitch) {
        const auto search = [&](const std::wstring& client) {
            net::HttpRequest request;
            request.url = query.empty() ? SoundCloudTrendingUrl(client) : SoundCloudWebSearchUrl(query, client);
            AddWebHeaders(request, service);
            request.redirects = true; // the headers carry no credential
            return request;
        };
        if (FAILED(call(search, json))) return hr;
        results = ParseSoundCloudTracks(json);
        return S_OK;
    }
    const auto gql = [&](const std::string& body, TwitchKind what, bool top, net::JsonValue& out) {
        const auto request = [&](const std::wstring& client) {
            net::HttpRequest post;
            post.method = L"POST";
            post.url = L"https://gql.twitch.tv/gql";
            post.headers = L"Client-Id: " + client + L"\r\nContent-Type: application/json\r\n";
            AddWebHeaders(post, service);
            post.body = body;
            return post;
        };
        if (FAILED(call(request, out))) return hr;
        results = top ? ParseTwitchTopLive(out) : ParseTwitchWeb(out, what);
        if (results.empty() && !(error = ServiceError(out)).empty()) return hr = HRESULT_FROM_WIN32(ERROR_INVALID_DATA); // GraphQL: errors come with HTTP 200
        return hr = S_OK;
    };
    if (query.empty()) return gql(TwitchTopLiveQuery(), TwitchKind::Channels, true, json);
    if (FAILED(gql(TwitchWebQuery(TwitchKind::Channels, query, 20), TwitchKind::Channels, false, json))) return hr;
    ExactChannelFirst(results, query);
    if (kind == TwitchKind::Channels || results.empty()) {
        if (kind != TwitchKind::Channels) results.clear();
        return S_OK;
    }
    const std::wstring id = results.front().id;
    net::JsonValue list;
    return gql(TwitchWebQuery(kind, id, 20), kind, false, list);
}

} // namespace

HRESULT Search(Service service, TwitchKind kind, std::wstring_view typed, bool keyless, std::vector<SearchResult>& results,
               std::wstring& error) {
    results.clear();
    error.clear();
    if (service != Service::YouTube && service != Service::SoundCloud && service != Service::Twitch && !IsCatalog(service)) return E_INVALIDARG;
    const std::wstring query = text::CleanQuery(typed);
    const bool youtube = service == Service::YouTube, twitch = service == Service::Twitch, catalog = IsCatalog(service);
    const bool browse = query.empty();
    if (browse && (youtube || (twitch && kind != TwitchKind::Channels) || (catalog && service != Service::Audius)))
        return S_OK; // nothing to list without a query
    const std::wstring key = youtube ? ReadSecret(kYouTubeKey) : std::wstring();
    const std::wstring client = youtube || catalog ? std::wstring() : ReadSecret(twitch ? kTwitchId : kSoundCloudId);
    const std::wstring secret = youtube || catalog ? std::wstring() : ReadSecret(twitch ? kTwitchSecret : kSoundCloudSecret);
    const bool keyed = !browse && !catalog && (youtube ? !key.empty() : !client.empty() && !secret.empty());
    if (!keyed && !keyless && !catalog) return S_FALSE;

    const std::wstring cacheKey = std::to_wstring(static_cast<int>(service)) + L"|" + std::to_wstring(static_cast<int>(kind)) +
                                  (catalog ? L"|open|" : keyed ? L"|api|" : L"|web|") + text::Lower(query);
    if (g_cache.Find(cacheKey, results)) return S_OK;
    const HRESULT hr = catalog ? CatalogSearch(service, query, results, error)
                       : keyed ? ApiSearch(service, kind, query, key, client, secret, results, error)
                               : WebSearch(service, kind, query, results, error);
    if (FAILED(hr)) {
        results.clear();
        return hr;
    }
    for (SearchResult& result : results) { // NFD titles (common from macOS uploads) must match NFC text typed in a filter
        result.title = text::Nfc(result.title);
        result.author = text::Nfc(result.author);
        result.detail = text::Nfc(result.detail);
    }
    // An empty answer may be transient: ask again next time. Live streams change too fast to be kept.
    if (!results.empty() && !(browse && twitch)) g_cache.Store(cacheKey, results);
    return S_OK;
}

} // namespace maximus_studio::online
