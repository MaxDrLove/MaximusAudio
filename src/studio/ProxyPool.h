#pragma once
// Free proxy fallback for the Player: a pool of free public HTTP proxies, refreshed from public lists and TESTED before use.
// A web radio or an IPTV channel that cannot be played directly (blocked in the user's country) is retried through one of
// them, by way of a local relay (StreamRelay.h). The module has no user interface.
//
// OPT-IN. Nothing here touches the network through a free proxy unless the user turned the option on (`Enabled`, the
// DWORD ProxyFallback of HKCU\Software\MaximusAudio\Player, default 0): Refresh, TestProxy, Pick and the relay all fail
// with ERROR_ACCESS_DENIED until then. A free proxy sees the user's IP address and, over plain HTTP, the address and the
// bytes of the stream: the UI must say so. Only two kinds of requests ever go through a proxy: the content of a stream
// the user chose, and the two checks below. Never an API call, a key, a credential, a cookie, a list or any user data;
// net::HttpSend refuses such a request by itself (headers with credentials, user information in the address, a body,
// a loopback/private/link-local target...). The lists themselves are fetched directly, with the system proxy settings.
// No address (proxy or stream) is written to a log; the pool file holds only the addresses of public proxies.
// At most 16 connections are open through free proxies at any time (checks and relay together, the relay first).
//
// Public sources (HTTP 200, plain text unless noted; `Refresh` reads them in parallel, a failing one does not matter):
//   proxifly       https://raw.githubusercontent.com/proxifly/free-proxy-list/main/proxies/protocols/http/data.txt
//   proxifly-json  https://raw.githubusercontent.com/proxifly/free-proxy-list/main/proxies/all/data.json (JSON, countries)
//   proxifly-<CC>  https://raw.githubusercontent.com/proxifly/free-proxy-list/main/proxies/countries/<CC>/data.txt (only
//                  when a country is requested)
//   TheSpeedX      https://raw.githubusercontent.com/TheSpeedX/PROXY-List/master/http.txt
//   monosans       https://raw.githubusercontent.com/monosans/proxy-list/main/proxies/http.txt
//   vakhov         https://raw.githubusercontent.com/vakhov/fresh-proxy-list/master/http.txt
//   hideip.me      https://raw.githubusercontent.com/zloi-user/hideip.me/main/http.txt (ip:port:Country name)
//   ProxyScrape    https://api.proxyscrape.com/v4/free-proxy-list/get?request=display_proxies&protocol=http&proxy_format=ipport&format=text&timeout=5000
//   geonode        https://proxylist.geonode.com/api/proxy-list?limit=100&page=1&sort_by=lastChecked&sort_type=desc&protocols=http (JSON)
// Tests replace the table with `SetSourcesForTests`.
//
// A candidate becomes a working proxy only after `TestProxy`: GET http://www.msftconnecttest.com/connecttest.txt must
// answer 200 with exactly "Microsoft Connect Test" (a proxy that injects pages or rewrites content fails), and
// GET https://www.gstatic.com/generate_204 (CONNECT, normal certificate validation) must answer 204, else the proxy is
// kept for plain http streams only (`https` false). The working set is kept in %LOCALAPPDATA%\MaximusAudio\Proxies\.
#include "Network.h"
#include "StudioCore.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::proxy {

// ---- Opt-in ------------------------------------------------------------------------------------------------------
bool Enabled();
void SetEnabled(bool enabled);
void SetEnabledForTests(std::optional<bool> value); // overrides the registry (nullopt restores it)

// ---- Candidate lists ---------------------------------------------------------------------------------------------
enum class Protocol { Http, Https, Socks4, Socks5 };
struct Candidate {
    std::wstring address; // "a.b.c.d:port", a canonical public IPv4 address
    std::wstring country; // ISO 3166 alpha-2 when known (a plain ASCII name that is not in the table is kept as written)
    Protocol protocol = Protocol::Http; // SOCKS candidates are parsed but never used: WinHTTP speaks to HTTP proxies only
};
constexpr size_t kMaxCandidates = 20000;
constexpr size_t kMaxListBytes = 8u << 20;
// Candidates of a list: "ip:port" lines, http(s)://ip:port, socks4/socks5://ip:port, "ip:port:Country name", "ip port"
// tables, comments (# and //), BOM, CRLF/LF/CR, trailing junk, and JSON (a proxifly array, a geonode {"data":[...]}).
// Only canonical dotted-quad PUBLIC IPv4 addresses are kept (no host name, IPv6, leading zero, octal, hex or integer
// form, no private, loopback, link-local, documentation or multicast range) on a port that is not a well-known
// non-HTTP service. Duplicates are merged (the first country seen wins). Linear time and bounded memory for any input.
std::vector<Candidate> ParseList(std::string_view text, size_t limit = kMaxCandidates);
// "a.b.c.d:port" in canonical form (public address, usable port): the same rules as ParseList.
bool IsValidAddress(std::wstring_view address);

struct Source {
    std::wstring name;
    std::wstring url;
    std::wstring country; // ISO code: the proxies of a country list without country information are of that country
};
std::vector<Source> DefaultSources(std::wstring_view country = {});
void SetSourcesForTests(std::optional<std::vector<Source>> sources); // nullopt restores the built-in table

// ---- Connection budget -------------------------------------------------------------------------------------------
// Every connection through a free proxy holds one of 16 permits for as long as it is open. The relay is served first.
class Permit {
public:
    Permit() = default;
    Permit(Permit&& other) noexcept : held_(other.held_) { other.held_ = false; }
    Permit& operator=(Permit&& other) noexcept;
    Permit(const Permit&) = delete;
    Permit& operator=(const Permit&) = delete;
    ~Permit() { Release(); }
    explicit operator bool() const { return held_; }
    void Release();

private:
    friend Permit AcquirePermit(bool, DWORD, net::Cancellation*);
    bool held_ = false;
};
constexpr size_t kMaxConnections = 16;
// Waits up to `waitMs` for a permit; the result is false (nothing held) on time-out or cancellation.
Permit AcquirePermit(bool relay, DWORD waitMs, net::Cancellation* cancel = nullptr);
size_t ActiveConnections();
size_t PeakConnections(bool reset = false);

// ---- Check -------------------------------------------------------------------------------------------------------
struct TestOptions {
    std::wstring httpUrl = L"http://www.msftconnecttest.com/connecttest.txt";
    std::string httpBody = "Microsoft Connect Test"; // the exact body expected
    std::wstring httpsUrl = L"https://www.gstatic.com/generate_204";
    DWORD httpsStatus = 204;
    bool checkHttps = true;
    DWORD connectTimeoutMs = 3000; // WinHTTP resolve/connect/send/receive timeouts of each check
    DWORD totalTimeoutMs = 6000;   // both checks together
    net::Cancellation* cancel = nullptr;
};
struct TestResult {
    enum class Failure { None, Disabled, Invalid, Busy, Unreachable, Timeout, Status, Body, Cancelled };
    bool working = false;     // the http check passed
    bool https = false;       // the CONNECT / certificate check passed too
    DWORD latencyMs = 0;      // duration of the http check
    DWORD httpsLatencyMs = 0; // duration of the https check
    DWORD status = 0;         // status of the last answer received
    HRESULT error = S_OK;
    Failure failure = Failure::None;
};
// S_OK: the proxy passed the http check (see `https`). Otherwise the failure is in `result`.
HRESULT TestProxy(std::wstring_view address, const TestOptions& options, TestResult& result);

// ---- The pool ----------------------------------------------------------------------------------------------------
struct Proxy {
    std::wstring address;     // "ip:port"
    std::wstring country;     // ISO 3166 alpha-2, empty if unknown
    bool https = false;       // a CONNECT to an https site worked with a valid certificate
    DWORD latencyMs = 0;      // of the last http check
    ULONGLONG checkedAt = 0;  // Unix time (seconds) of the last successful check
    int failures = 0;         // consecutive failures (3 remove the proxy)
};

struct RefreshProgress {
    size_t candidates = 0; // tests planned: the proxies kept from the last run and the new candidates, at most maxTests
    size_t tested = 0;
    size_t working = 0;
    std::wstring source;   // list being read, or the list of the candidate being tested ("saved": kept from the last run)
};
struct RefreshOptions {
    std::wstring country;      // preferred country (ISO alpha-2): its proxies are tested first and ranked first
    size_t maxTests = 300;     // candidates tested per refresh
    size_t concurrency = 16;   // simultaneous tests, 1..16
    size_t maxWorking = 30;    // stop as soon as that many proxies work
    DWORD maxMs = 120000;      // never longer, whatever happens
    bool force = false;        // read the lists again although they were read less than 5 minutes ago
    TestOptions test;
    std::function<bool(const RefreshProgress&)> progress; // called about every 100 ms; false cancels the refresh
};
struct SourceReport {
    std::wstring name;
    size_t candidates = 0; // HTTP proxies parsed from the list, before merging the duplicates of the other lists
    HRESULT error = S_OK;  // reading the list (ERROR_BAD_NET_RESP: the status was not 200)
    DWORD status = 0;
    bool cached = false;   // not read again: the candidates of the last reading were used
    size_t nonHttp = 0;    // SOCKS entries, left out
};
struct RefreshResult {
    size_t candidates = 0; // distinct candidates: proxies kept from the last run and addresses of the lists
    size_t tested = 0;
    size_t working = 0;    // proxies that passed in this run, kept ones included
    size_t https = 0;      // of which also pass the https (CONNECT) check
    size_t kept = 0;       // proxies of the previous run that passed again
    bool cancelled = false;
    bool timedOut = false;
    bool listsFromCache = false;
    ULONGLONG milliseconds = 0;
    std::vector<SourceReport> sources;
};
// Synchronous (run it on a worker thread). Re-tests the proxies kept from the last run first, then candidates of the
// lists in random order, and stores the working set. S_OK when the run completed, ERROR_CANCELLED, ERROR_ACCESS_DENIED
// (not enabled), ERROR_BUSY (already running), ERROR_NOT_FOUND (no candidate at all).
HRESULT Refresh(const RefreshOptions& options, RefreshResult& result);

std::vector<Proxy> Working(std::wstring_view country = {}); // best first: country, no failure, https, latency
std::optional<Proxy> Pick(std::wstring_view country, const std::vector<std::wstring>& excluded = {}); // nullopt if not enabled
void Report(std::wstring_view address, bool ok); // 3 consecutive failures remove the proxy; a success resets the count
size_t Count();
ULONGLONG LastRefresh(); // Unix time, 0 if never
void Clear();            // forgets every proxy and the cached lists, in memory and on disk

// %LOCALAPPDATA%\MaximusAudio\Proxies\ (proxies.txt, candidates.txt); tests move it. Reloads the pool from there.
void SetStorageDirectory(std::filesystem::path directory);
std::filesystem::path StorageDirectory();
// Adds proxies without testing them (tests, and the relay's unit tests).
void AddForTests(const std::vector<Proxy>& proxies);

} // namespace maximus_studio::proxy
