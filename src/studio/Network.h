#pragma once
// Shared HTTP, JSON and URL toolkit of the studio (implemented in Network.cpp on top of WinHTTP). Used by the online
// catalogs, the Player, UPnP browsing and casting, and the free-proxy pool. Requests block: call them from worker threads.
#include "StudioCore.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace maximus_studio::net {

// Requests are synchronous: call them off the UI thread. No cookies: only the MaximusAudio/<version> user agent and
// the user-supplied keys accompany a request.
struct HttpResult {
    DWORD status = 0;
    std::string body;
    DWORD retryAfter = 0;  // Retry-After header in seconds (429, 503), 0 if missing
    std::wstring finalUrl; // Player only: effective URL of the response, after redirects
};
// GET http(s): S_OK as soon as a response arrives, whatever its status; body limited to `maxBytes`.
HRESULT HttpGet(std::wstring_view url, HttpResult& result, size_t maxBytes = 4u << 20);

// Lets another thread (or a timer) abort the requests that are blocked in HttpSend / HttpStream: pass it as
// HttpRequest::cancel. The aborted calls fail with HRESULT_FROM_WIN32(ERROR_CANCELLED). The object must outlive every
// request that uses it. A Cancellation built from a parent is cancelled together with it (the parent must outlive it).
class Cancellation {
public:
    Cancellation() = default;
    explicit Cancellation(Cancellation& parent);
    ~Cancellation();
    Cancellation(const Cancellation&) = delete;
    Cancellation& operator=(const Cancellation&) = delete;
    void Cancel();                         // sticky
    void CancelAfter(DWORD milliseconds);  // Cancel() once the time is over; replaces an earlier deadline
    void ClearDeadline();                  // the deadline no longer applies (no effect once cancelled)
    bool Cancelled() const;
    // Used by HttpSend / HttpStream: Attach returns false if already cancelled; Detach returns true if the caller still
    // owns the request handle (false: Cancel() closed it already).
    bool Attach(void* request);
    bool Detach(void* request);

private:
    void Adopt(Cancellation* child);
    void Release(Cancellation* child);
    mutable std::mutex mutex_;
    bool cancelled_ = false;
    std::vector<void*> requests_;
    std::vector<Cancellation*> children_;
    Cancellation* parent_ = nullptr;
    void* timer_ = nullptr;
};

// Progress of a long transfer shown by a progress dialog (RunTransfer): the worker updates the byte counters while the
// dialog on the UI thread reads them and can cancel through the embedded Cancellation. total stays 0 when unknown.
struct TransferProgress {
    Cancellation cancel;
    std::atomic<uint64_t> done{0}, total{0};
};

// Everything one request needs; the fields not listed in the comments below have the obvious meaning.
struct HttpRequest {
    enum class MediaRead { None, Playlist, Probe, Icy, Sample };
    std::wstring method = L"GET";
    std::wstring url;
    std::wstring headers; // "Name: value\r\n" lines, sent after the Accept header
    std::wstring accept;  // Accept header value; empty: JSON (anything for the Player's media reads)
    bool redirects = false; // follow redirects although `headers` is set: only for headers that carry no credential
    std::string body;
    size_t maxBytes = 4u << 20;
    bool direct = false;  // local network (casting devices): no proxy
    // Player: status before the body; Probe reads only the first byte; Icy (with "Icy-MetaData: 1" in `headers`) returns
    // as the body the first metadata block of a radio stream, ERROR_NOT_SUPPORTED if the server sends none; Sample
    // returns the first `maxBytes` of the body and closes the connection (a live stream never ends).
    MediaRead mediaRead = MediaRead::None;
    // Free-proxy fallback (see ProxyPool.h): "host:port" of an HTTP proxy used INSTEAD of the system proxy (WinHTTP named
    // proxy; an https target goes through CONNECT with the normal certificate validation). Meant only for the content of
    // a stream the user chose and the proxy checks: the request is refused with E_INVALIDARG when `direct` is also set,
    // when it is not a GET or HEAD without body, when `headers` or `accept` carry a credential (Authorization,
    // Proxy-Authorization, Cookie, X-Api-Key, anything named *token*, *secret*, *auth*...), when the URL has user
    // information, is not http(s), targets a non-public address (loopback, private, link-local..., or "localhost":
    // WinHTTP would even connect to those directly, around the proxy) or a non-HTTP service port. Redirects are
    // followed (at most 5) only to targets that pass the same rules; authentication and cookies are disabled.
    std::wstring proxy;
    DWORD timeoutMs = 0;           // resolve, connect, send and receive timeout in milliseconds; 0: the defaults
    Cancellation* cancel = nullptr; // aborts the request from another thread
};
HRESULT HttpSend(const HttpRequest& request, HttpResult& result);
// Tests only: while set, `transport` answers every request instead of the network (null restores it). It receives the
// request as given, `proxy` and `timeoutMs` included, once the proxy rules above are checked.
using Transport = HRESULT (*)(const HttpRequest& request, HttpResult& result);
void SetTransport(Transport transport);

// Rules shared by HttpSend (proxy set), ProxyPool and StreamRelay.
bool IsPublicIPv4(uint32_t address);           // host byte order; false: 0/8 10/8 100.64/10 127/8 169.254/16 172.16/12
                                               // 192.0.0/24 192.0.2/24 192.168/16 198.18/15 198.51.100/24 203.0.113/24 224/4 240/4
bool IsPublicHost(std::wstring_view host);     // host of a URL: name, IPv4 in any notation ("127.1", "0x7f.1", "2130706433"), [IPv6]
bool IsServicePort(unsigned port);             // well-known non-HTTP port (SMTP, SSH, databases...) a proxy must never reach
HRESULT CheckProxyTarget(std::wstring_view url); // S_OK, or E_INVALIDARG: not http(s), user information, non-public host, service port
// Tests only: while on, loopback addresses and "localhost" count as public (fake proxies and servers run on 127.0.0.1).
void AllowPrivateProxyTargetsForTests(bool allow);

// Streaming GET or HEAD through an HTTP proxy (`HttpRequest::proxy`, mandatory; same rules as HttpSend): the status and
// the headers first, then the body piece by piece. Nothing is decompressed and no redirect is followed: the caller
// sees the raw answer. A live stream never ends, so there is no size limit; the caller stops reading.
class HttpStream {
public:
    HttpStream();
    ~HttpStream();
    HttpStream(const HttpStream&) = delete;
    HttpStream& operator=(const HttpStream&) = delete;
    // Sends the request and reads the status line and the headers; S_OK for any status.
    HRESULT Open(const HttpRequest& request);
    // Anonymous GET through the normal Windows connection. The caller validates each redirect.
    HRESULT OpenDownload(const std::wstring& url, Cancellation& cancel);
    DWORD Status() const;
    const std::wstring& Headers() const;                  // "HTTP/1.1 200 OK\r\nName: value\r\n...", as received
    std::wstring Header(std::wstring_view name) const;    // first value of a header (case-insensitive), empty if missing
    HRESULT Read(void* buffer, DWORD size, DWORD& read);  // read == 0: the body is complete
    void Close();

private:
    HRESULT OpenStream(const HttpRequest& request);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
// Form encoding of name and value pairs, for POST bodies of the application/x-www-form-urlencoded kind.
std::string FormBody(const std::vector<std::pair<std::wstring, std::wstring>>& fields);

// Conversions between UTF-16 (Windows strings) and UTF-8 (HTTP and JSON text).
std::wstring Utf8ToWide(std::string_view text);
std::string WideToUtf8(std::wstring_view text);
std::wstring UrlEncode(std::wstring_view text); // query component, UTF-8 as %XX (space: %20)

// One parsed JSON node: only the member that matches `kind` is meaningful (number, text, items or members). Objects keep
// their members in document order; the getters below look a member up by name with a fallback value.
struct JsonValue {
    enum class Kind { Null, Bool, Number, String, Array, Object };
    Kind kind = Kind::Null;
    bool boolean = false;
    double number = 0.0;
    std::wstring text;
    std::vector<JsonValue> items;
    std::vector<std::pair<std::wstring, JsonValue>> members;

    const JsonValue* Find(std::wstring_view key) const;
    std::wstring String(std::wstring_view key) const;
    double Number(std::wstring_view key, double fallback = 0.0) const;
    bool Bool(std::wstring_view key, bool fallback = false) const;
};
// Complete UTF-8 JSON document; false if the syntax is invalid or nested too deeply. `tolerant` (answers of web
// services): a lone surrogate becomes U+FFFD, raw control characters and unknown escapes are kept instead of
// rejecting the whole document.
bool ParseJson(std::string_view utf8, JsonValue& out, bool tolerant = false);

} // namespace maximus_studio::net
