#pragma once
// Loopback relay of the free proxy fallback (ProxyPool.h). The Media Engine cannot be given a proxy per source, so it
// reads the stream from this local HTTP server instead, which fetches it through a tested free proxy. OPT-IN like the
// pool: Open and Probe fail with ERROR_ACCESS_DENIED until the user turned the option on, and every request re-checks it.
//
// The server listens on 127.0.0.1 only (never 0.0.0.0: no firewall prompt), on an ephemeral port, and starts with the
// first Open. Call Shutdown() when the application exits (it is idempotent and never waits for a client or a proxy; a
// static destructor calls it as a safety net). Every Open creates a session: a 128-bit random token, the first segment
// of the address it returns. The relay answers
//   GET|HEAD /<token>/<base64url(address)>/<hint>     (anything else: 405; unknown token or malformed path: 404)
// provided there is no Origin header and the Host is exactly 127.0.0.1:<port> (403: DNS rebinding) and the head of the
// request is complete within 5 s and 16 KB (408, 431). At most 8 clients at once (the others get 503).
//
// The stream goes through the best proxy of the pool (country, https-capable for an https address) over a WinHTTP named
// proxy, nothing decompressed, without Accept-Encoding, Cookie, Authorization or Proxy-* headers; only Range and
// Icy-MetaData of the client are passed on. Status, Content-Type, Content-Length, Content-Range, Accept-Ranges and the
// icy-*/ice-* headers come back, the hop-by-hop ones do not; the body is streamed as it arrives (never buffered, a live
// stream never ends), `Connection: close`. A proxy that fails (cannot connect, answers 407/400/403/5xx, an HTML page or
// anything that is not media, closes before the first byte) is passed over and the next one is tried transparently, four
// proxies at most, then 502. The failure is reported to the pool at once when it is the proxy's own (cannot connect,
// time-out, 407); when it could as well be the origin's (an error status, a page instead of media, an empty or unreadable
// answer such as the "ICY 200 OK" of an old Shoutcast server, which WinHTTP rejects) it is charged only if another proxy
// then got through, so that a dead origin does not empty the pool. The proxy that worked is kept for the session (the
// segments of an HLS stream keep one exit address) until it fails.
// HLS playlists (content type of a playlist, or a body that starts with #EXTM3U; 2 MB at most) are read whole and every
// URI (segments, variants, URI="..." attributes) becomes an address of the same session; the rest is unchanged.
#include "ProxyPool.h"
#include "StudioCore.h"

#include <string>
#include <string_view>

namespace maximus_studio::relay {

constexpr size_t kMaxClients = 8;
constexpr size_t kMaxHeaderBytes = 16 * 1024;
constexpr DWORD kHeaderTimeoutMs = 5000;
constexpr size_t kMaxPlaylistBytes = 2u << 20;
constexpr int kMaxTries = 4;       // proxies tried for one request
constexpr int kProbeTries = 3;     // proxies tried by Probe
constexpr size_t kMaxUrlBytes = 8000;

// The address to give to the Media Engine: http://127.0.0.1:<port>/<token>/<base64url(address)>/<hint>, where the hint
// is the last path segment of the address, cleaned ("stream.mp3", "index.m3u8"; "stream" if there is none): the Media
// Engine picks its demultiplexer from it, the relay ignores it. Empty, with `error`, when the option is off
// (ERROR_ACCESS_DENIED), the address is not an http(s) address without user information or targets a loopback, private,
// link-local address, "localhost" or a service port (E_INVALIDARG), the pool has no working proxy (ERROR_NOT_FOUND) or
// the server cannot start. The target name is resolved by the proxy, never here. `country`: preferred proxy country.
std::wstring Open(std::wstring_view url, std::wstring_view country, HRESULT* error = nullptr);
void Shutdown();
bool Running();
unsigned short Port(); // 0 when not running

// Fetches the first 4 KB of `url` through up to 3 proxies and reports whether they are media: what iptv::IsMediaSample
// recognizes, an HLS manifest (iptv::ReadManifest, not DRM), or an Icy (Shoutcast/Icecast) answer. Same gates as Open.
struct ProbeResult {
    enum class Kind { None, Stream, Hls, Icy };
    bool media = false;
    Kind kind = Kind::None;
    std::wstring proxy;   // address of the proxy of the last try (the one that delivered when `media`)
    std::wstring country; // its country
    DWORD status = 0;     // status of that answer
    DWORD latencyMs = 0;  // time to the first 4 KB through that proxy
    int tries = 0;
    HRESULT error = S_OK; // S_OK when `media`
};
bool Probe(std::wstring_view url, std::wstring_view country, ProbeResult& result);

// Tests only: time to the first byte and to connect/send/receive of one try (defaults 10 s and 6 s); 0 restores them.
void SetTimeoutsForTests(DWORD firstByteMs, DWORD upstreamMs);

// ---- Building blocks (pure; exposed for the tests) -----------------------------------------------------------------
std::string Base64UrlEncode(std::string_view bytes); // no padding
bool Base64UrlDecode(std::string_view text, std::string& bytes); // alphabet A-Z a-z 0-9 - _, no padding, canonical only
std::string FileNameHint(std::wstring_view url);      // [A-Za-z0-9._-], 64 characters at most, "stream" when empty

struct Request {
    bool head = false;     // HEAD
    std::string token;     // 32 lowercase hexadecimal digits
    std::wstring url;      // address to fetch: http(s), public host, no user information
    std::string range;     // Range header, valid ("bytes=0-", "bytes=10-20") or empty
    bool icy = false;      // Icy-MetaData: 1
};
// Judges the head of a client request (everything up to the blank line included). Returns 0 and fills `request`, or the
// status to answer: 400 (malformed: bad line or header, obsolete line folding, no Host, a body), 405 (not GET/HEAD),
// 403 (an Origin header, a Host other than 127.0.0.1:<port>, a target that is not allowed), 404 (token or path), 431.
int ParseRequest(std::string_view head, unsigned port, Request& request);

// `prefix` is "http://127.0.0.1:<port>/<token>/". Every URI of the playlist (non-tag lines, URI= and SERVER-URI=
// attributes of the #EXT-X-* tags) that resolves, against `base`, to an http(s) address becomes prefix + base64url(address
// without its #fragment) + "/" + hint; everything else, line ends included, is copied unchanged.
std::string RewritePlaylist(std::string_view playlist, std::wstring_view base, std::string_view prefix);

// How the answer of a proxy is judged before the first byte is relayed. Strong and Weak both make the relay try the next
// proxy; Strong is the proxy's own fault (407, Proxy-Authenticate), Weak could be the origin's (an error status, a page
// instead of media).
enum class Judgement { Pass, Playlist, Weak, Strong };
// `firstBytes`: the beginning of the body (empty for HEAD or when `bodyExpected` is false).
Judgement Judge(DWORD status, bool proxyAuthenticate, std::string_view contentType, std::string_view firstBytes, bool bodyExpected);

} // namespace maximus_studio::relay
