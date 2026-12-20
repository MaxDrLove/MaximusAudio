// Offline test of the free proxy fallback: the proxy support of the HTTP layer (Network.h), the pool (ProxyPool.h) and the
// loopback relay (StreamRelay.h). Everything runs against servers of the loopback interface: "free proxies" that speak the
// real proxy protocol (absolute-URI requests, CONNECT) and map the made-up host origin.test to the origin server (a direct
// lookup of that name fails, so what reaches the origin proves the request travelled through the proxy), and an origin that
// serves a radio stream with Icy metadata and Range support, HLS playlists, HTML pages and errors. A watchdog reports a hang
// instead of stalling the run.
//   maximus_studio_proxy_test.exe                    the offline test (CTest)
//   maximus_studio_proxy_test.exe --live [country]   real refresh from the real public sources: informational, not CTest
//   maximus_studio_proxy_test.exe --verbose          also prints the duration of every phase
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include "PrivateRegistry.h"
#include "MediaDownload.h"
#include "ProxyPool.h"
#include "StreamRelay.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#pragma comment(lib, "iphlpapi.lib")

namespace net = maximus_studio::net;
namespace proxy = maximus_studio::proxy;
namespace relay = maximus_studio::relay;
namespace fs = std::filesystem;

namespace {

// ---- Checks ------------------------------------------------------------------------------------------------------
std::atomic<int> g_failures{0};
std::atomic<int> g_checks{0};
std::atomic<const char*> g_phase{"start"};
std::atomic<const char*> g_step{""};
bool g_verbose = false;
ULONGLONG g_phaseStart = 0;

void Check(bool ok, const char* what) {
    ++g_checks;
    if (ok) return;
    std::fprintf(stderr, "FAIL [%s]: %s\n", g_phase.load(), what);
    ++g_failures;
}
void Check(bool ok, const std::string& what) { Check(ok, what.c_str()); }

void Phase(const char* name) {
    const ULONGLONG now = GetTickCount64();
    if (g_verbose && g_phaseStart) std::printf("  %-34s %6llu ms\n", g_phase.load(), now - g_phaseStart);
    g_phase = name;
    g_step = "";
    g_phaseStart = now;
}

// Where a long phase is at, so that the report of a hang says more than the phase.
void Step(const char* name) { g_step = name; }

// Detail lines of the verbose run (timings and counts that help to understand a slow or failing phase).
void Note(const std::string& text) {
    if (g_verbose) std::printf("      %s\n", text.c_str());
}

// A hang is reported (with the phase it happened in) and ends the process: it never stalls the build. The temporary
// folder of the run is removed first, so that even a hung run leaves nothing behind.
class Watchdog {
public:
    Watchdog(DWORD milliseconds, fs::path cleanup) {
        thread_ = std::thread([this, milliseconds, cleanup = std::move(cleanup)] {
            std::unique_lock lock(mutex_);
            if (changed_.wait_for(lock, std::chrono::milliseconds(milliseconds), [this] { return done_; })) return;
            std::fprintf(stderr, "WATCHDOG: the test hung in \"%s\" at \"%s\" (%d checks, %d failures)\n", g_phase.load(), g_step.load(), g_checks.load(),
                         g_failures.load());
            std::fflush(stderr);
            std::fflush(stdout);
            std::error_code ignored;
            if (!cleanup.empty()) fs::remove_all(cleanup, ignored);
            TerminateProcess(GetCurrentProcess(), 3);
        });
    }
    ~Watchdog() {
        {
            std::lock_guard lock(mutex_);
            done_ = true;
        }
        changed_.notify_all();
        thread_.join();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool done_ = false;
    std::thread thread_;
};

// ---- Text helpers ------------------------------------------------------------------------------------------------
std::wstring W(std::string_view text) { return std::wstring(text.begin(), text.end()); }
std::string N(std::wstring_view text) {
    std::string out;
    for (const wchar_t c : text) out += static_cast<char>(c);
    return out;
}
bool Has(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }
std::string Lower(std::string text) {
    for (char& c : text)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return text;
}
ULONGLONG Now() { return GetTickCount64(); }

// MP3-like bytes (a frame sync, then pseudo-random data): the same for the same (size, seed).
std::string Pattern(size_t size, uint32_t seed) {
    std::string data(size, '\0');
    uint32_t x = seed * 2654435761u + 12345u;
    for (char& c : data) {
        x = x * 1664525u + 1013904223u;
        c = static_cast<char>(x >> 24);
    }
    if (size >= 4) {
        data[0] = static_cast<char>(0xFF);
        data[1] = static_cast<char>(0xFB);
        data[2] = static_cast<char>(0x90);
        data[3] = static_cast<char>(0x64);
    }
    return data;
}

// A second, independent base64url (RFC 4648 without padding) so that the relay's encoder is not checked against itself.
std::string RefBase64Url(const std::string& bytes) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    uint32_t bits = 0;
    int count = 0;
    for (const unsigned char byte : bytes) {
        bits = (bits << 8) | byte;
        count += 8;
        while (count >= 6) {
            out += alphabet[(bits >> (count - 6)) & 63];
            count -= 6;
        }
    }
    if (count > 0) out += alphabet[(bits << (6 - count)) & 63];
    return out;
}

// ---- Sockets -----------------------------------------------------------------------------------------------------
struct Winsock {
    Winsock() {
        WSADATA data{};
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~Winsock() {
        if (ok) WSACleanup();
    }
    bool ok = false;
};

void SetTimeout(SOCKET s, DWORD milliseconds) {
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&milliseconds), sizeof(milliseconds));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&milliseconds), sizeof(milliseconds));
}

SOCKET ListenLoopback(unsigned short& port) {
    const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int size = sizeof(address);
    if (bind(s, reinterpret_cast<sockaddr*>(&address), size) != 0 || listen(s, 64) != 0 ||
        getsockname(s, reinterpret_cast<sockaddr*>(&address), &size) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    port = ntohs(address.sin_port);
    return s;
}

SOCKET Dial(unsigned short port, DWORD milliseconds = 4000) {
    const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    SetTimeout(s, milliseconds);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons(port);
    if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

void CloseSocket(SOCKET& s) {
    if (s != INVALID_SOCKET) closesocket(s);
    s = INVALID_SOCKET;
}

bool SendAll(SOCKET s, std::string_view data) {
    while (!data.empty()) {
        const int sent = send(s, data.data(), static_cast<int>(std::min<size_t>(data.size(), 1u << 20)), 0);
        if (sent <= 0) return false;
        data.remove_prefix(static_cast<size_t>(sent));
    }
    return true;
}

// Reads until the peer closes, the timeout of the socket or `milliseconds` passes, or `limit` bytes are read.
std::string ReadAll(SOCKET s, size_t limit = 64u << 20, ULONGLONG milliseconds = 20000) {
    std::string data;
    char buffer[16384];
    const ULONGLONG end = Now() + milliseconds;
    while (data.size() < limit && Now() < end) {
        const int got = recv(s, buffer, sizeof(buffer), 0);
        if (got <= 0) break;
        data.append(buffer, static_cast<size_t>(got));
    }
    return data;
}

// A server side: true once the peer closed or reset the connection (bytes that arrive are dropped).
bool PeerClosed(SOCKET s, const std::atomic<bool>& stop, DWORD milliseconds) {
    SetTimeout(s, 25);
    const ULONGLONG end = Now() + milliseconds;
    char buffer[512];
    while (!stop && Now() < end) {
        const int got = recv(s, buffer, sizeof(buffer), 0);
        if (got == 0) return true;
        if (got < 0 && WSAGetLastError() != WSAETIMEDOUT) return true;
    }
    return false;
}

void Pause(DWORD milliseconds, const std::atomic<bool>& stop) {
    for (const ULONGLONG end = Now() + milliseconds; !stop && Now() < end;) Sleep(10);
}

bool ReadHead(SOCKET s, std::string& head, const std::atomic<bool>& stop, DWORD milliseconds = 6000) {
    SetTimeout(s, 100);
    const ULONGLONG end = Now() + milliseconds;
    char buffer[4096];
    head.clear();
    while (!stop && Now() < end && head.size() < (1u << 20)) {
        const int got = recv(s, buffer, sizeof(buffer), 0);
        if (got == 0) return false;
        if (got < 0) {
            if (WSAGetLastError() == WSAETIMEDOUT) continue;
            return false;
        }
        head.append(buffer, static_cast<size_t>(got));
        if (head.find("\r\n\r\n") != std::string::npos) return true;
    }
    return false;
}

void ResetConnection(SOCKET s) {
    const linger abortive{1, 0};
    setsockopt(s, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&abortive), sizeof(abortive));
}

// A server of the loopback interface: an acceptor and one thread per connection. Stop() closes every connection and
// joins every thread, whatever the handlers are waiting for.
class TcpServer {
public:
    using Handler = std::function<void(SOCKET, TcpServer&)>;

    explicit TcpServer(Handler handler) : handler_(std::move(handler)) {
        listener_ = ListenLoopback(port_);
        if (listener_ != INVALID_SOCKET) acceptor_ = std::thread([this] { Accept(); });
    }
    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;
    ~TcpServer() { Stop(); }

    bool ok() const { return listener_ != INVALID_SOCKET; }
    unsigned short port() const { return port_; }
    const std::atomic<bool>& stopping() const { return stopping_; }
    size_t accepted() const { return accepted_; }

    void Stop() {
        if (stopping_.exchange(true)) return;
        if (acceptor_.joinable()) acceptor_.join();
        std::vector<std::thread> threads;
        {
            std::lock_guard lock(mutex_);
            for (const SOCKET s : open_) shutdown(s, SD_BOTH);
            threads = std::move(threads_);
        }
        for (std::thread& thread : threads) thread.join();
        if (listener_ != INVALID_SOCKET) closesocket(listener_);
        listener_ = INVALID_SOCKET;
    }

private:
    void Accept() {
        while (!stopping_) {
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(listener_, &ready);
            const timeval wait{0, 20000};
            const int pending = select(0, &ready, nullptr, nullptr, &wait);
            if (pending == SOCKET_ERROR) {
                Sleep(10);
                continue;
            }
            if (pending != 1) continue;
            const SOCKET client = accept(listener_, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            ++accepted_;
            std::lock_guard lock(mutex_);
            open_.insert(client);
            threads_.emplace_back([this, client] {
                handler_(client, *this);
                std::lock_guard guard(mutex_);
                open_.erase(client);
                closesocket(client);
            });
        }
    }

    Handler handler_;
    SOCKET listener_ = INVALID_SOCKET;
    unsigned short port_ = 0;
    std::atomic<bool> stopping_{false};
    std::atomic<size_t> accepted_{0};
    std::thread acceptor_;
    std::mutex mutex_;
    std::set<SOCKET> open_;
    std::vector<std::thread> threads_;
};

// ---- HTTP messages -----------------------------------------------------------------------------------------------
struct Head {
    std::string text, method, target;
    std::map<std::string, std::string> headers; // lower-case names
    std::string Header(const char* name) const {
        const auto found = headers.find(name);
        return found == headers.end() ? std::string() : found->second;
    }
    std::string Path() const { return target.substr(0, target.find('?')); }
};

Head ParseHead(const std::string& text) {
    Head head;
    head.text = text;
    size_t pos = 0;
    bool first = true;
    while (pos < text.size()) {
        size_t end = text.find("\r\n", pos);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(pos, end - pos);
        pos = end + 2;
        if (line.empty()) break;
        if (first) {
            first = false;
            const size_t a = line.find(' '), b = a == std::string::npos ? a : line.find(' ', a + 1);
            if (a != std::string::npos && b != std::string::npos) {
                head.method = line.substr(0, a);
                head.target = line.substr(a + 1, b - a - 1);
            }
            continue;
        }
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string value = line.substr(colon + 1);
        value.erase(0, value.find_first_not_of(" \t"));
        head.headers[Lower(line.substr(0, colon))] = value;
    }
    return head;
}

const char* Reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 302: return "Found";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 407: return "Proxy Authentication Required";
    case 416: return "Range Not Satisfiable";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default: return "Status";
    }
}

std::string Response(int status, const std::string& headers, const std::string& body, bool length = true) {
    return "HTTP/1.1 " + std::to_string(status) + " " + Reason(status) + "\r\n" + headers +
           (length ? "Content-Length: " + std::to_string(body.size()) + "\r\n" : std::string()) + "Connection: close\r\n\r\n" + body;
}

struct Url {
    std::string host, path;
    unsigned short port = 80;
};
bool ParseAbsolute(const std::string& target, Url& url) {
    if (target.compare(0, 7, "http://") != 0) return false;
    const size_t end = target.find('/', 7);
    std::string authority = target.substr(7, end == std::string::npos ? std::string::npos : end - 7);
    url.path = end == std::string::npos ? "/" : target.substr(end);
    const size_t colon = authority.find(':');
    url.port = 80;
    if (colon != std::string::npos) {
        url.port = static_cast<unsigned short>(std::atoi(authority.c_str() + colon + 1));
        authority.resize(colon);
    }
    url.host = authority;
    return !url.host.empty();
}

// ---- The origin --------------------------------------------------------------------------------------------------
struct Resource {
    int status = 200;
    std::string type, body;
};

class Origin {
public:
    static constexpr size_t kStreamBytes = 20000, kFileBytes = 40000, kMetaInterval = 2048, kSegmentBytes = 188 * 8;

    Origin() : server_([this](SOCKET s, TcpServer& t) { Serve(s, t); }) {}
    bool ok() const { return server_.ok(); }
    unsigned short port() const { return server_.port(); }
    std::string Host() const { return "origin.test:" + std::to_string(port()); }
    std::string Base() const { return "http://" + Host(); }
    std::wstring Url(const std::string& path) const { return W(Base() + path); }
    std::wstring DirectUrl(const std::string& path) const { return L"http://127.0.0.1:" + std::to_wstring(port()) + W(path); }
    void Stop() { server_.Stop(); }

    void Set(const std::string& path, const std::string& type, std::string body, int status = 200) {
        std::lock_guard lock(mutex_);
        resources_[path] = {status, type, std::move(body)};
    }
    size_t Hits(const std::string& path) const {
        std::lock_guard lock(mutex_);
        return static_cast<size_t>(std::count_if(heads_.begin(), heads_.end(), [&](const Head& h) { return h.Path() == path; }));
    }
    std::string LastHead(const std::string& path) const {
        std::lock_guard lock(mutex_);
        for (auto it = heads_.rbegin(); it != heads_.rend(); ++it)
            if (it->Path() == path) return it->text;
        return {};
    }
    size_t Requests() const {
        std::lock_guard lock(mutex_);
        return heads_.size();
    }

    // The bytes of /stream.mp3 as served: with an Icy metadata block after every 2048 bytes when requested.
    static std::string StreamBody(bool icy) {
        const std::string raw = Pattern(kStreamBytes, 1);
        if (!icy) return raw;
        std::string out;
        size_t block = 0;
        for (size_t pos = 0; pos < raw.size(); pos += kMetaInterval) {
            const size_t size = std::min(kMetaInterval, raw.size() - pos);
            out.append(raw, pos, size);
            if (size < kMetaInterval) break;
            if (block++ == 0) {
                std::string meta = "StreamTitle='Artist - Song';";
                meta.resize(32, '\0');
                out += '\x02';
                out += meta;
            } else {
                out += '\0';
            }
        }
        return out;
    }
    static std::string Segment(int number) {
        std::string data(kSegmentBytes, static_cast<char>(number));
        for (size_t i = 0; i < data.size(); i += 188) data[i] = 0x47;
        return data;
    }

    std::string MasterPlaylist() const {
        return "#EXTM3U\n#EXT-X-VERSION:3\n"
               "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"English, stereo\",URI=\"audio/en.m3u8?lang=en\"\n"
               "#EXT-X-STREAM-INF:BANDWIDTH=128000,CODECS=\"mp4a.40.2,avc1.4d401e\",AUDIO=\"aud\"\n"
               "media.m3u8\n"
               "#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=50000,URI=\"iframe.m3u8\"\n";
    }
    std::string MediaPlaylist() const {
        return "#EXTM3U\r\n#EXT-X-VERSION:3\r\n#EXT-X-TARGETDURATION:4\r\n"
               "#EXT-X-KEY:METHOD=AES-128,URI=\"key.bin?k=1\",IV=0x00000000000000000000000000000001\r\n"
               "#EXT-X-MAP:URI=\"init.mp4\"\r\n"
               "#EXTINF:4.0,\r\nseg1.ts\r\n"
               "#EXTINF:4.0,\r\n" + Base() + "/hls/seg2.ts?x=1#frag\r\n"
               "#EXTINF:4.0,\r\n/hls/seg3.ts\r\n"
               "#EXT-X-ENDLIST\r\n";
    }

    std::atomic<int> liveOpened{0}, liveClosed{0};

private:
    void Serve(SOCKET s, TcpServer& t) {
        std::string text;
        if (!ReadHead(s, text, t.stopping())) return;
        const Head head = ParseHead(text);
        const std::string path = head.Path();
        const bool isHead = head.method == "HEAD";
        std::optional<Resource> resource;
        {
            std::lock_guard lock(mutex_);
            heads_.push_back(head);
            if (const auto found = resources_.find(path); found != resources_.end()) resource = found->second;
        }
        if (resource) {
            SendAll(s, Response(resource->status, resource->type.empty() ? std::string() : "Content-Type: " + resource->type + "\r\n",
                                isHead ? std::string() : resource->body));
            return;
        }
        if (path == "/stream.mp3") {
            const bool icy = head.Header("icy-metadata") == "1";
            std::string out = "HTTP/1.0 200 OK\r\nContent-Type: audio/mpeg\r\nicy-name: Test Radio\r\n";
            if (icy) out += "icy-metaint: 2048\r\nicy-br: 128\r\n";
            out += "\r\n";
            if (!isHead) out += StreamBody(icy);
            SendAll(s, out);
        } else if (path == "/file.mp3") {
            ServeFile(s, head);
        } else if (path == "/live.mp3") {
            ++liveOpened;
            if (!SendAll(s, "HTTP/1.0 200 OK\r\nContent-Type: audio/mpeg\r\nicy-name: Live\r\n\r\n")) {
                ++liveClosed;
                return;
            }
            const std::string chunk = Pattern(1024, 3);
            while (!t.stopping()) {
                if (!SendAll(s, chunk)) break;
                Sleep(5);
            }
            ++liveClosed;
        } else if (path == "/stall.mp3") {
            SendAll(s, "HTTP/1.0 200 OK\r\nContent-Type: audio/mpeg\r\n\r\n" + Pattern(2000, 4));
            PeerClosed(s, t.stopping(), 60000);
        } else if (path == "/icy-odd.mp3") {
            SendAll(s, "HTTP/1.0 200 OK\r\nContent-Type: audio/aacp\r\nicy-name: Odd\r\nicy-genre: Test\r\n\r\n" + std::string("\x01\x02\x03\x04", 4) +
                           std::string(4000, '\x05'));
        } else if (path == "/hls/master.m3u8") {
            SendAll(s, Response(200, "Content-Type: application/vnd.apple.mpegurl\r\n", isHead ? std::string() : MasterPlaylist()));
        } else if (path == "/hls/media.m3u8") {
            SendAll(s, Response(200, "Content-Type: application/x-mpegURL\r\n", isHead ? std::string() : MediaPlaylist()));
        } else if (path == "/hls/plain.m3u8") {
            SendAll(s, Response(200, "Content-Type: text/plain\r\n", "#EXTM3U\n#EXTINF:1,\nseg1.ts\n"));
        } else if (path.rfind("/hls/seg", 0) == 0) {
            SendAll(s, Response(200, "Content-Type: video/mp2t\r\n", isHead ? std::string() : Segment(path.size() > 8 ? path[8] - '0' : 0)));
        } else if (path == "/hls/init.mp4") {
            SendAll(s, Response(200, "Content-Type: video/mp4\r\n", std::string("\0\0\0\x18" "ftypisom", 12) + std::string(12, '\0')));
        } else if (path == "/hls/key.bin") {
            SendAll(s, Response(200, "Content-Type: application/octet-stream\r\n", std::string(16, '\x7B')));
        } else if (path == "/error.html") {
            SendAll(s, Response(200, "Content-Type: text/html\r\n", "<html><body>This stream is not available in your country</body></html>"));
        } else if (path == "/lies.mp3") {
            SendAll(s, Response(200, "Content-Type: audio/mpeg\r\n", "<!DOCTYPE html><html><body>not audio</body></html>"));
        } else if (path == "/redirect") {
            SendAll(s, Response(302, "Location: /stream.mp3\r\n", {}));
        } else if (path == "/redirect-absolute") {
            SendAll(s, Response(302, "Location: " + Base() + "/stream.mp3\r\n", {}));
        } else if (path == "/redirect-private") {
            SendAll(s, Response(302, "Location: http://10.0.0.1/x\r\n", {}));
        } else if (path == "/redirect-userinfo") {
            SendAll(s, Response(302, "Location: http://user:pw@" + Host() + "/stream.mp3\r\n", {}));
        } else if (path == "/redirect-port") {
            SendAll(s, Response(302, "Location: http://origin.test:25/x\r\n", {}));
        } else if (path == "/redirect-ftp") {
            SendAll(s, Response(302, "Location: ftp://origin.test/x\r\n", {}));
        } else if (path == "/redirect-loop") {
            SendAll(s, Response(302, "Location: /redirect-loop\r\n", {}));
        } else {
            SendAll(s, Response(404, "Content-Type: text/plain\r\n", "missing"));
        }
    }

    void ServeFile(SOCKET s, const Head& head) {
        const std::string body = Pattern(kFileBytes, 2);
        const std::string common = "Content-Type: audio/mpeg\r\nAccept-Ranges: bytes\r\nETag: \"v1\"\r\n";
        long long first = -1, last = -1;
        const std::string range = head.Header("range");
        if (!range.empty()) {
            const int fields = sscanf_s(range.c_str(), "bytes=%lld-%lld", &first, &last);
            const long long size = static_cast<long long>(body.size());
            if (fields >= 1 && first < 0) {
                first = std::max(0ll, size + first);
                last = size - 1;
            } else if (fields == 1) {
                last = size - 1;
            }
            if (fields < 1 || first >= size || last < first) {
                SendAll(s, Response(416, "Content-Range: bytes */" + std::to_string(size) + "\r\n", {}));
                return;
            }
            last = std::min(last, size - 1);
            const std::string part = body.substr(static_cast<size_t>(first), static_cast<size_t>(last - first + 1));
            SendAll(s, Response(206, common + "Content-Range: bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(size) + "\r\n",
                                head.method == "HEAD" ? std::string() : part, head.method != "HEAD"));
            return;
        }
        std::string out = "HTTP/1.1 200 OK\r\n" + common + "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
        if (head.method != "HEAD") out += body;
        SendAll(s, out);
    }

    mutable std::mutex mutex_;
    std::map<std::string, Resource> resources_;
    std::vector<Head> heads_;
    TcpServer server_; // last: its threads start in the constructor
};

// ---- The free proxy ----------------------------------------------------------------------------------------------
enum class Mode { Good, Html, WrongBody, CloseAtOnce, Garbage, Stall, StallMid, Redirect, Huge, ProxyAuth, Forbidden, Kill, ServerError };

struct Behavior {
    Mode mode = Mode::Good;
    DWORD delayMs = 0;
    size_t cutAfter = 0; // Kill and StallMid: bytes of the answer forwarded before the cut
    bool reset = false;  // Kill: reset the connection instead of closing it
};

// A loopback HTTP proxy. Good answers the two checks of the pool itself and forwards origin.test to the origin; the other
// modes misbehave the way free proxies do. A CONNECT is answered 200 and closed (Good), refused (Forbidden), dropped
// (CloseAtOnce), left unanswered (Stall)...
class FakeProxy {
public:
    explicit FakeProxy(Mode mode = Mode::Good) : server_([this](SOCKET s, TcpServer& t) { Serve(s, t); }) { behavior_.mode = mode; }
    bool ok() const { return server_.ok(); }
    unsigned short port() const { return server_.port(); }
    std::wstring Address() const { return L"127.0.0.1:" + std::to_wstring(port()); }
    void Stop() { server_.Stop(); }

    void SetBehavior(Behavior behavior) {
        std::lock_guard lock(mutex_);
        behavior_ = behavior;
    }
    void SetMode(Mode mode) {
        std::lock_guard lock(mutex_);
        behavior_.mode = mode;
    }
    void SetPathBehavior(const std::string& needle, Behavior behavior) {
        std::lock_guard lock(mutex_);
        overrides_.emplace_back(needle, behavior);
    }
    size_t Connections() const { return server_.accepted(); }
    size_t Requests() const {
        std::lock_guard lock(mutex_);
        return lines_.size();
    }
    size_t Matching(const std::string& text) const {
        std::lock_guard lock(mutex_);
        return static_cast<size_t>(std::count_if(lines_.begin(), lines_.end(), [&](const std::string& l) { return Has(l, text); }));
    }
    std::vector<std::string> Lines() const {
        std::lock_guard lock(mutex_);
        return lines_;
    }
    std::string LastHead() const {
        std::lock_guard lock(mutex_);
        return heads_.empty() ? std::string() : heads_.back();
    }
    std::string HeadMatching(const std::string& text) const {
        std::lock_guard lock(mutex_);
        for (auto it = heads_.rbegin(); it != heads_.rend(); ++it)
            if (Has(it->substr(0, it->find("\r\n")), text)) return *it;
        return {};
    }

private:
    Behavior BehaviorFor(const std::string& target) const {
        std::lock_guard lock(mutex_);
        for (const auto& [needle, behavior] : overrides_)
            if (Has(target, needle)) return behavior;
        return behavior_;
    }

    void Serve(SOCKET s, TcpServer& t) {
        std::string text;
        if (!ReadHead(s, text, t.stopping())) return;
        const Head head = ParseHead(text);
        {
            std::lock_guard lock(mutex_);
            lines_.push_back(text.substr(0, text.find("\r\n")));
            heads_.push_back(text);
        }
        const Behavior b = BehaviorFor(head.target);
        if (b.delayMs) Pause(b.delayMs, t.stopping());
        if (head.method == "CONNECT") {
            switch (b.mode) {
            case Mode::CloseAtOnce: return;
            case Mode::Stall: PeerClosed(s, t.stopping(), 60000); return;
            case Mode::Forbidden: SendAll(s, Response(403, {}, {})); return;
            default: SendAll(s, "HTTP/1.1 200 Connection established\r\n\r\n"); Pause(30, t.stopping()); return;
            }
        }
        switch (b.mode) {
        case Mode::Html:
            SendAll(s, Response(200, "Content-Type: text/html\r\n", "<html><body>Welcome to the free proxy! <script>ads()</script></body></html>"));
            return;
        case Mode::WrongBody:
            SendAll(s, Response(200, "Content-Type: text/plain\r\n", "Microsoft Connect Tesu"));
            return;
        case Mode::CloseAtOnce: return;
        case Mode::Garbage: SendAll(s, std::string("\x01\x02" "garbage\x7F\xFF\r\n\r\n")); return;
        case Mode::Stall: PeerClosed(s, t.stopping(), 60000); return;
        case Mode::Redirect: SendAll(s, Response(302, "Location: http://origin.test/elsewhere\r\n", {})); return;
        case Mode::ProxyAuth: SendAll(s, Response(407, "Proxy-Authenticate: Basic realm=\"free\"\r\n", {})); return;
        case Mode::Forbidden: SendAll(s, Response(403, "Content-Type: text/plain\r\n", "forbidden")); return;
        case Mode::ServerError: SendAll(s, Response(503, "Content-Type: text/html\r\n", "<html>overloaded</html>")); return;
        case Mode::Huge: {
            if (!SendAll(s, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 100000000\r\nConnection: close\r\n\r\n")) return;
            const std::string chunk(65536, 'x');
            for (int i = 0; i < 128 && !t.stopping(); ++i)
                if (!SendAll(s, chunk)) return;
            return;
        }
        case Mode::Good:
        case Mode::StallMid:
        case Mode::Kill: Forward(s, head, b, t); return;
        }
    }

    void Forward(SOCKET client, const Head& head, const Behavior& b, TcpServer& t) {
        Url url;
        if (!ParseAbsolute(head.target, url)) {
            SendAll(client, Response(400, {}, {}));
            return;
        }
        if (url.host == "www.msftconnecttest.com" && url.path == "/connecttest.txt") {
            SendAll(client, Response(200, "Content-Type: text/plain\r\n", "Microsoft Connect Test"));
            return;
        }
        if (url.host == "www.gstatic.com" && url.path == "/generate_204") {
            SendAll(client, "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n");
            return;
        }
        if (url.host == "captive.test") {
            SendAll(client, Response(200, "Content-Type: text/html\r\n", "<html><body>Log in to the network</body></html>"));
            return;
        }
        if (url.host != "origin.test") {
            SendAll(client, Response(502, {}, {}));
            return;
        }
        SOCKET up = Dial(url.port, 3000);
        if (up == INVALID_SOCKET) {
            SendAll(client, Response(502, {}, {}));
            return;
        }
        std::string request = head.method + " " + url.path + " HTTP/1.1\r\nHost: " + url.host + ":" + std::to_string(url.port) + "\r\n";
        for (const auto& [name, value] : head.headers) {
            if (name == "host" || name == "connection" || name == "proxy-connection" || name == "proxy-authorization") continue;
            request += name + ": " + value + "\r\n";
        }
        request += "Connection: close\r\n\r\n";
        if (SendAll(up, request)) Pump(client, up, b, t);
        CloseSocket(up);
    }

    void Pump(SOCKET client, SOCKET up, const Behavior& b, TcpServer& t) {
        size_t sent = 0;
        char buffer[8192];
        while (!t.stopping()) {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(client, &readable);
            FD_SET(up, &readable);
            const timeval wait{0, 50000};
            const int pending = select(0, &readable, nullptr, nullptr, &wait);
            if (pending == SOCKET_ERROR) return;
            if (pending == 0) continue;
            if (FD_ISSET(client, &readable) && recv(client, buffer, sizeof(buffer), 0) <= 0) return;
            if (!FD_ISSET(up, &readable)) continue;
            const int got = recv(up, buffer, sizeof(buffer), 0);
            if (got <= 0) return;
            size_t size = static_cast<size_t>(got);
            const bool cut = b.cutAfter && sent + size >= b.cutAfter;
            if (cut) size = b.cutAfter - sent;
            if (size && !SendAll(client, std::string_view(buffer, size))) return;
            sent += size;
            if (!cut) continue;
            if (b.mode == Mode::Kill) {
                if (b.reset) ResetConnection(client);
            } else if (b.mode == Mode::StallMid) {
                PeerClosed(client, t.stopping(), 60000);
            }
            return;
        }
    }

    mutable std::mutex mutex_;
    Behavior behavior_;
    std::vector<std::pair<std::string, Behavior>> overrides_;
    std::vector<std::string> lines_, heads_;
    TcpServer server_; // last: its threads start in the constructor
};

std::wstring DeadAddress() {
    unsigned short port = 0;
    SOCKET s = ListenLoopback(port);
    CloseSocket(s);
    return L"127.0.0.1:" + std::to_wstring(port);
}

proxy::Proxy Entry(const std::wstring& address, const wchar_t* country = L"", bool https = false, DWORD latencyMs = 100, int failures = 0,
                   ULONGLONG checkedAt = 0) {
    proxy::Proxy entry;
    entry.address = address;
    entry.country = country;
    entry.https = https;
    entry.latencyMs = latencyMs;
    entry.failures = failures;
    entry.checkedAt = checkedAt;
    return entry;
}

// The pool holds exactly these proxies, the first one being the best (lowest latency).
void SetPool(const std::vector<std::wstring>& addresses) {
    proxy::Clear();
    std::vector<proxy::Proxy> list;
    DWORD latency = 10;
    for (const std::wstring& address : addresses) list.push_back(Entry(address, L"", false, latency += 10));
    proxy::AddForTests(list);
}

void ResetState() {
    relay::Shutdown();
    relay::SetTimeoutsForTests(0, 0);
    proxy::SetSourcesForTests(std::nullopt);
    proxy::Clear();
    net::SetTransport(nullptr);
    net::AllowPrivateProxyTargetsForTests(false);
    proxy::SetEnabledForTests(true);
}

struct Got {
    HRESULT hr = E_FAIL;
    net::HttpResult http;
};

Got Send(const std::wstring& url, const std::wstring& proxyAddress, const std::wstring& headers = L"", DWORD timeoutMs = 4000) {
    Got got;
    net::HttpRequest request;
    request.url = url;
    request.proxy = proxyAddress;
    request.headers = headers;
    request.timeoutMs = timeoutMs;
    request.accept = L"*/*";
    request.maxBytes = 8u << 20;
    got.hr = net::HttpSend(request, got.http);
    return got;
}

// ---- HttpRequest::proxy ------------------------------------------------------------------------------------------
std::atomic<int> g_transportCalls{0};
net::HttpRequest g_transportSeen;

HRESULT CountingTransport(const net::HttpRequest& request, net::HttpResult& result) {
    ++g_transportCalls;
    g_transportSeen = request;
    result = {};
    result.status = 200;
    result.body = "from-transport";
    return S_OK;
}

void TestHttpProxy(Origin& origin) {
    Phase("network: proxy requests");
    ResetState();
    FakeProxy good;
    Check(good.ok(), "a fake proxy listens");
    const std::wstring url = origin.Url("/file.mp3");
    const std::string fileBody = Pattern(Origin::kFileBytes, 2);

    const Got through = Send(url, good.Address());
    Check(through.hr == S_OK && through.http.status == 200 && through.http.body == fileBody, "proxy: the stream is fetched through the proxy");
    Check(good.Matching("GET http://" + origin.Host() + "/file.mp3 HTTP/1.1") == 1, "proxy: the proxy received an absolute-URI request");
    Check(Has(good.HeadMatching("/file.mp3"), "\r\nHost: " + origin.Host() + "\r\n"), "proxy: Host header of the origin");

    net::HttpRequest direct;
    direct.url = url;
    direct.direct = true;
    direct.timeoutMs = 2500;
    net::HttpResult directResult;
    if (SUCCEEDED(net::HttpSend(direct, directResult))) std::printf("NOTE: origin.test resolves on this network (DNS hijack): the direct lookup check is skipped\n");

    const size_t before = good.Connections();
    net::HttpRequest plain;
    plain.url = origin.DirectUrl("/file.mp3");
    plain.direct = true;
    net::HttpResult plainResult;
    Check(SUCCEEDED(net::HttpSend(plain, plainResult)) && plainResult.status == 200 && plainResult.body == fileBody, "no proxy: the request goes straight to the origin");
    Check(good.Connections() == before, "no proxy: an empty proxy field leaves the proxy alone");

    // https goes through CONNECT, never as a clear-text request
    {
        FakeProxy tunnel;
        const Got closed = Send(L"https://secure.test/stream", tunnel.Address());
        Check(FAILED(closed.hr) || closed.http.status != 200, "CONNECT: a tunnel that closes is not a success");
        Check(tunnel.Matching("CONNECT secure.test:443 HTTP/1.1") >= 1, "CONNECT: an https URL goes through a CONNECT"); // WinHTTP retries a tunnel that closes
        Check(tunnel.Matching("GET ") == 0, "CONNECT: no clear-text request for an https URL");
        FakeProxy refuse(Mode::Forbidden);
        const Got denied = Send(L"https://secure.test:8443/x", refuse.Address());
        Check(FAILED(denied.hr) || denied.http.status != 200, "CONNECT: a refused tunnel is not a success");
        Check(refuse.Matching("CONNECT secure.test:8443 HTTP/1.1") >= 1, "CONNECT: the port of the URL is kept");
    }

    // what a request through a proxy may never carry
    net::SetTransport(CountingTransport);
    g_transportCalls = 0;
    const auto headers = [](const wchar_t* text) { return [text](net::HttpRequest& r) { r.headers = text; }; };
    const auto address = [](const std::wstring& text) { return [text](net::HttpRequest& r) { r.url = text; }; };
    const std::wstring host = W(origin.Host());
    struct Case {
        const char* name;
        std::function<void(net::HttpRequest&)> change;
    };
    const std::vector<Case> refused = {
        {"Authorization", headers(L"Authorization: Bearer abc\r\n")},
        {"authorization in lower case", headers(L"authorization: Basic YTpi\r\n")},
        {"AUTHORIZATION in upper case", headers(L"AUTHORIZATION: x\r\n")},
        {"Cookie", headers(L"Cookie: a=b\r\n")},
        {"Cookie after another header", headers(L"Range: bytes=0-\r\nCookie: a=b\r\n")},
        {"Cookie after a bare LF", headers(L"Range: bytes=0-\nCookie: a=b\r\n")},
        {"Cookie after a bare CR", headers(L"Range: bytes=0-\rCookie: a=b\r\n")},
        {"Proxy-Authorization", headers(L"Proxy-Authorization: Basic x\r\n")},
        {"X-Api-Key", headers(L"X-Api-Key: 1234\r\n")},
        {"Api-Key", headers(L"Api-Key: 1234\r\n")},
        {"X-Auth-Token", headers(L"X-Auth-Token: t\r\n")},
        {"X-Session-Id", headers(L"X-Session-Id: s\r\n")},
        {"X-Amz-Security-Token", headers(L"X-Amz-Security-Token: s\r\n")},
        {"Set-Cookie", headers(L"Set-Cookie: a=b\r\n")},
        {"credential in the Accept value", [](net::HttpRequest& r) { r.accept = L"*/*\r\nCookie: a=b"; }},
        {"header name with a space", headers(L"Bad Header: x\r\n")},
        {"header without a colon", headers(L"Range bytes=0-\r\n")},
        {"control character in a value", headers(L"X-Test: a\x01 b\r\n")},
        {"user and password in the URL", address(L"http://user:pass@" + host + L"/file.mp3")},
        {"user in the URL", address(L"http://user@" + host + L"/")},
        {"@ trick", address(L"http://origin.test@evil.test/")},
        {"backslash", address(L"http://origin.test\\@evil.test/")},
        {"ftp", address(L"ftp://origin.test/file")},
        {"file", address(L"file:///C:/Windows/win.ini")},
        {"ws", address(L"ws://origin.test/")},
        {"scheme-relative", address(L"//origin.test/x")},
        {"no scheme", address(L"origin.test/x")},
        {"javascript", address(L"javascript:alert(1)")},
        {"empty host", address(L"http:///x")},
        {"no host", address(L"http://:80/")},
        {"port 0", address(L"http://origin.test:0/")},
        {"port 70000", address(L"http://origin.test:70000/")},
        {"space in the URL", address(L"http://origin.test/a b")},
        {"non-ASCII host", address(L"http://origin\u00E9.test/")},
        {"loopback address", address(L"http://127.0.0.1:" + std::to_wstring(origin.port()) + L"/file.mp3")},
        {"localhost", address(L"http://localhost:" + std::to_wstring(origin.port()) + L"/")},
        {"localhost with a dot", address(L"http://LOCALHOST./")},
        {"a name under .localhost", address(L"http://foo.localhost/")},
        {"private 10/8", address(L"http://10.1.2.3/")},
        {"private 192.168/16", address(L"http://192.168.1.10/")},
        {"private 172.16/12", address(L"http://172.16.0.1/")},
        {"private 172.31", address(L"http://172.31.255.255/")},
        {"cloud metadata address", address(L"http://169.254.169.254/latest/meta-data")},
        {"carrier-grade NAT", address(L"http://100.64.0.1/")},
        {"unspecified address", address(L"http://0.0.0.0/")},
        {"multicast", address(L"http://224.0.0.1/")},
        {"127.1", address(L"http://127.1/")},
        {"hexadecimal loopback", address(L"http://0x7f.0.0.1/")},
        {"integer loopback", address(L"http://2130706433/")},
        {"octal loopback", address(L"http://017700000001/")},
        {"IPv6 loopback", address(L"http://[::1]/")},
        {"IPv6 link-local", address(L"http://[fe80::1]/")},
        {"IPv4-mapped IPv6 loopback", address(L"http://[::ffff:127.0.0.1]/")},
        {".local name", address(L"http://printer.local/")},
        {".lan name", address(L"http://nas.lan/")},
        {".internal name", address(L"http://router.internal/")},
        {"single-label name", address(L"http://intranet/")},
        {"SMTP port", address(L"http://origin.test:25/")},
        {"SSH port", address(L"http://origin.test:22/")},
        {"MySQL port", address(L"http://origin.test:3306/")},
        {"Redis port", address(L"http://origin.test:6379/")},
        {"RDP port over https", address(L"https://origin.test:3389/")},
        {"direct with a proxy", [](net::HttpRequest& r) { r.direct = true; }},
        {"POST", [](net::HttpRequest& r) { r.method = L"POST"; r.body = "x=1"; }},
        {"PUT", [](net::HttpRequest& r) { r.method = L"PUT"; }},
        {"a body", [](net::HttpRequest& r) { r.body = "abc"; }},
        {"proxy with a scheme", [](net::HttpRequest& r) { r.proxy = L"http://127.0.0.1:8080"; }},
        {"proxy with user information", [](net::HttpRequest& r) { r.proxy = L"user:pw@127.0.0.1:8080"; }},
        {"proxy without a port", [](net::HttpRequest& r) { r.proxy = L"127.0.0.1"; }},
        {"proxy port 0", [](net::HttpRequest& r) { r.proxy = L"127.0.0.1:0"; }},
        {"proxy port 99999", [](net::HttpRequest& r) { r.proxy = L"127.0.0.1:99999"; }},
        {"proxy with a space", [](net::HttpRequest& r) { r.proxy = L"1.2.3.4 :80"; }},
        {"proxy list", [](net::HttpRequest& r) { r.proxy = L"1.2.3.4:80,5.6.7.8:80"; }},
        {"proxy by protocol", [](net::HttpRequest& r) { r.proxy = L"https=1.2.3.4:80"; }},
        {"proxy without a host", [](net::HttpRequest& r) { r.proxy = L":8080"; }},
    };
    const size_t connections = good.Connections();
    for (const Case& c : refused) {
        net::HttpRequest request;
        request.url = url;
        request.proxy = good.Address();
        request.timeoutMs = 2000;
        c.change(request);
        net::HttpResult result;
        Check(net::HttpSend(request, result) == E_INVALIDARG, std::string("refused with a proxy: ") + c.name);
    }
    Check(g_transportCalls == 0, "refused requests never reach the transport");
    Check(good.Connections() == connections, "refused requests never reach the proxy");
    net::SetTransport(nullptr);

    // what is accepted
    const Got ranged = Send(url, good.Address(), L"Range: bytes=10-109\r\nIcy-MetaData: 1\r\nCache-Control: no-cache\r\n");
    Check(ranged.hr == S_OK && ranged.http.status == 206 && ranged.http.body == fileBody.substr(10, 100), "proxy: Range, Icy-MetaData and Cache-Control are allowed");
    Check(Has(good.HeadMatching("/file.mp3"), "\r\nRange: bytes=10-109\r\n"), "proxy: the Range header reaches the proxy");
    const Got followed = Send(origin.Url("/redirect"), good.Address());
    Check(followed.hr == S_OK && followed.http.status == 200 && followed.http.body == Origin::StreamBody(false), "proxy: a redirect of the origin is followed through the proxy");
    const Got notFollowed = Send(origin.Url("/redirect"), good.Address(), L"Cache-Control: no-cache\r\n");
    Check(notFollowed.hr == S_OK && notFollowed.http.status == 302, "proxy: a request with its own headers does not follow redirects");
    const size_t privateBefore = good.Requests();
    const Got toPrivate = Send(origin.Url("/redirect-private"), good.Address());
    Check(FAILED(toPrivate.hr) || toPrivate.http.status != 200, "proxy: a redirect to a private address is refused");
    Check(good.Requests() == privateBefore + 1 && good.Matching("10.0.0.1") == 0, "proxy: the private address of the redirect never reached the proxy");

    // the hook of the tests gets the whole request
    net::SetTransport(CountingTransport);
    g_transportCalls = 0;
    net::HttpRequest hooked;
    hooked.url = url;
    hooked.proxy = good.Address();
    hooked.timeoutMs = 1234;
    net::HttpResult hookedResult;
    Check(net::HttpSend(hooked, hookedResult) == S_OK && g_transportCalls == 1 && g_transportSeen.proxy == good.Address() && g_transportSeen.timeoutMs == 1234 &&
              hookedResult.body == "from-transport",
          "SetTransport receives the proxy and the timeout");
    hooked.headers = L"Cookie: a=b\r\n";
    Check(net::HttpSend(hooked, hookedResult) == E_INVALIDARG && g_transportCalls == 1, "SetTransport is not called for a refused request");
    net::HttpRequest unproxied;
    unproxied.url = L"http://example.org/";
    Check(net::HttpSend(unproxied, hookedResult) == S_OK && g_transportCalls == 2 && g_transportSeen.proxy.empty() && g_transportSeen.timeoutMs == 0,
          "SetTransport still works without a proxy");
    net::SetTransport(nullptr);

    // the switch of the tests only moves the target rules
    Check(FAILED(net::CheckProxyTarget(L"http://127.0.0.1:8000/")) && FAILED(net::CheckProxyTarget(L"http://localhost/")), "target rules: loopback is refused");
    net::AllowPrivateProxyTargetsForTests(true);
    Check(SUCCEEDED(net::CheckProxyTarget(L"http://127.0.0.1:8000/")) && SUCCEEDED(net::CheckProxyTarget(L"http://localhost/")) &&
              FAILED(net::CheckProxyTarget(L"http://10.0.0.1/")) && FAILED(net::CheckProxyTarget(L"http://127.0.0.1:25/")),
          "target rules: the test switch only allows loopback");
    net::AllowPrivateProxyTargetsForTests(false);
    Check(net::IsPublicHost(L"example.org") && net::IsPublicHost(L"8.8.8.8") && !net::IsPublicHost(L"example") && !net::IsPublicHost(L"[::1]") &&
              net::IsPublicIPv4(0x08080808) && !net::IsPublicIPv4(0x0A000001) && net::IsServicePort(25) && !net::IsServicePort(8080),
          "target rules: IsPublicHost, IsPublicIPv4, IsServicePort");

    // cancellation and time-outs
    {
        FakeProxy stall(Mode::Stall);
        net::Cancellation cancel;
        net::HttpRequest request;
        request.url = url;
        request.proxy = stall.Address();
        request.timeoutMs = 30000;
        request.cancel = &cancel;
        cancel.CancelAfter(300);
        net::HttpResult result;
        const ULONGLONG start = Now();
        const HRESULT hr = net::HttpSend(request, result);
        Check(hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) && Now() - start < 2500, "cancel: a request stalled in a proxy ends when cancelled");
        net::HttpRequest shortRequest;
        shortRequest.url = url;
        shortRequest.proxy = stall.Address();
        shortRequest.timeoutMs = 500;
        const ULONGLONG begin = Now();
        Check(FAILED(net::HttpSend(shortRequest, result)) && Now() - begin < 9000, "timeoutMs: a stalled proxy is given up after the short timeout");
    }

    // the streaming interface
    {
        net::HttpRequest spec;
        spec.url = url;
        spec.proxy = good.Address();
        spec.timeoutMs = 4000;
        net::HttpStream stream;
        Check(SUCCEEDED(stream.Open(spec)) && stream.Status() == 200 && stream.Header(L"Content-Length") == L"40000" && stream.Header(L"content-type") == L"audio/mpeg",
              "stream: status and headers");
        std::string body;
        char buffer[1500];
        DWORD got = 0;
        int pieces = 0;
        while (SUCCEEDED(stream.Read(buffer, sizeof(buffer), got)) && got) {
            body.append(buffer, got);
            ++pieces;
        }
        Check(body == fileBody && pieces > 20, "stream: read piece by piece");
        net::HttpStream noProxy;
        spec.proxy.clear();
        Check(noProxy.Open(spec) == E_INVALIDARG, "stream: a proxy is mandatory");

        FakeProxy mid;
        mid.SetBehavior({Mode::StallMid, 0, 3000, false});
        net::Cancellation cancel;
        spec.proxy = mid.Address();
        spec.url = origin.Url("/live.mp3");
        spec.timeoutMs = 8000;
        spec.cancel = &cancel;
        net::HttpStream blocked;
        const HRESULT opened = blocked.Open(spec);
        Check(SUCCEEDED(opened) && blocked.Status() == 200, "stream: an endless stream opens");
        std::atomic<ULONGLONG> cancelledAt{0};
        std::thread canceller([&] {
            Sleep(500);
            cancelledAt = Now();
            cancel.Cancel();
        });
        size_t total = 0;
        HRESULT last = S_OK;
        for (;;) {
            last = blocked.Read(buffer, sizeof(buffer), got);
            if (FAILED(last) || !got) break;
            total += got;
        }
        const ULONGLONG ended = Now();
        canceller.join();
        Check(last == HRESULT_FROM_WIN32(ERROR_CANCELLED), "stream: a read blocked in the proxy is aborted by Cancel");
        Check(cancelledAt != 0 && ended - cancelledAt < 2000 && total > 0 && total <= 3000, "stream: the blocked read returned within 2 s of the cancel");
    }
}

fs::path MakeTempDirectory() {
    std::error_code ignored;
    fs::path directory = fs::temp_directory_path(ignored) / (L"maximus-proxy-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    fs::create_directories(directory, ignored);
    return directory;
}

// ---- Seeded generator and mutations ------------------------------------------------------------------------------
class Rng {
public:
    explicit Rng(uint64_t seed) : state_(seed ? seed : 0x9E3779B97F4A7C15ull) {}
    uint64_t Next() {
        state_ ^= state_ >> 12;
        state_ ^= state_ << 25;
        state_ ^= state_ >> 27;
        return state_ * 0x2545F4914F6CDD1Dull;
    }
    size_t Below(size_t n) { return n ? static_cast<size_t>(Next() % n) : 0; }

private:
    uint64_t state_;
};

std::string Escape(std::string_view text, size_t most = 160) {
    std::string out;
    for (size_t i = 0; i < text.size() && out.size() < most; ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        char piece[8];
        if (c == '\r') std::snprintf(piece, sizeof(piece), "\\r");
        else if (c == '\n') std::snprintf(piece, sizeof(piece), "\\n");
        else if (c < 0x20 || c > 0x7E) std::snprintf(piece, sizeof(piece), "\\x%02X", c);
        else std::snprintf(piece, sizeof(piece), "%c", c);
        out += piece;
    }
    return out;
}

std::string Mutate(std::string text, Rng& rng) {
    static const std::string_view kTokens[] = {":",  ".",   "\r", "\n",  "\r\n", "[",      "]",    "{",    "}",      "\"",       "\\",
                                               "0",  "255", "://", "socks5", "http", "https", " ",   "\t",   "#",      "//",       ",",
                                               ";",  "|",   "\xEF\xBB\xBF", "\xFF\xFE", "\xFF", std::string_view("\0", 1), "..", "::", "@", "%", " HTTP/1.1\r\n"};
    const size_t edits = 1 + rng.Below(8);
    for (size_t i = 0; i < edits; ++i) {
        const size_t at = rng.Below(text.size() + 1);
        switch (rng.Below(6)) {
        case 0:
            if (!text.empty()) text[std::min(at, text.size() - 1)] = static_cast<char>(rng.Below(256));
            break;
        case 1: text.insert(at, kTokens[rng.Below(std::size(kTokens))]); break;
        case 2:
            if (at < text.size()) text.erase(at, rng.Below(std::min<size_t>(32, text.size() - at) + 1));
            break;
        case 3:
            if (at < text.size()) text.insert(at, text.substr(at, rng.Below(std::min<size_t>(64, text.size() - at) + 1)));
            break;
        case 4: text.resize(at); break;
        default: text.insert(at, 1, static_cast<char>(rng.Below(256))); break;
        }
        if (text.size() > 200000) text.resize(200000);
    }
    return text;
}

// ---- ParseList ---------------------------------------------------------------------------------------------------
using proxy::Candidate;
using proxy::Protocol;

std::vector<std::wstring> Addresses(const std::vector<Candidate>& list) {
    std::vector<std::wstring> out;
    for (const Candidate& c : list) out.push_back(c.address);
    return out;
}

const Candidate* FindCandidate(const std::vector<Candidate>& list, const std::wstring& address) {
    for (const Candidate& c : list)
        if (c.address == address) return &c;
    return nullptr;
}

std::string ReplaceAll(std::string text, const std::string& from, const std::string& to) {
    for (size_t pos = 0; (pos = text.find(from, pos)) != std::string::npos; pos += to.size()) text.replace(pos, from.size(), to);
    return text;
}

std::string Utf16Text(const std::string& ascii, bool little) {
    std::string out = little ? "\xFF\xFE" : "\xFE\xFF";
    for (const char c : ascii) {
        if (little) {
            out += c;
            out += '\0';
        } else {
            out += '\0';
            out += c;
        }
    }
    return out;
}

std::string JoinAddresses(const std::vector<std::wstring>& addresses) {
    std::string text;
    for (const std::wstring& a : addresses) text += N(a) + "\n";
    return text;
}

// What every list of candidates must satisfy, whatever the input.
bool ValidList(const std::vector<Candidate>& list, size_t limit) {
    if (list.size() > limit) return false;
    std::set<std::wstring> seen;
    for (const Candidate& c : list) {
        if (!proxy::IsValidAddress(c.address) || !seen.insert(c.address).second || c.country.size() > 40) return false;
        for (const wchar_t ch : c.country)
            if (ch < 0x20 || ch == 0x7F) return false;
        if (static_cast<int>(c.protocol) < 0 || static_cast<int>(c.protocol) > 3) return false;
    }
    return true;
}

struct Timed {
    std::vector<Candidate> list;
    ULONGLONG ms = 0;
};

Timed TimedParse(const std::string& text, size_t limit = proxy::kMaxCandidates) {
    Timed timed;
    const ULONGLONG start = Now();
    timed.list = proxy::ParseList(text, limit);
    timed.ms = Now() - start;
    return timed;
}

std::string Quad(uint32_t ip) {
    char text[32];
    std::snprintf(text, sizeof(text), "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
    return text;
}

// An address that depends on i only: 20.x.x.x .. 35.x.x.x for i below a million (no reserved range there).
uint32_t PublicIp(uint32_t i) { return (20u + (i >> 16) % 200u) << 24 | (i & 0xFFFFu) << 8 | (1u + (i >> 8) % 250u); }

std::string ProxiflyJson() {
    return "[{\"proxy\":\"http://5.6.7.8:80\",\"protocol\":\"http\",\"ip\":\"5.6.7.8\",\"port\":80,\"https\":true,\"anonymity\":\"elite\",\"score\":1,"
           "\"geolocation\":{\"country\":\"FR\",\"city\":\"Paris\"}},\n"
           " {\"proxy\":\"socks5://9.9.9.9:1080\",\"protocol\":\"socks5\",\"ip\":\"9.9.9.9\",\"port\":1080,\"https\":false,\"anonymity\":\"elite\",\"score\":1,"
           "\"geolocation\":{\"country\":\"DE\",\"city\":\"Berlin\"}},\n"
           " {\"proxy\":\"http://10.0.0.1:80\",\"protocol\":\"http\",\"ip\":\"10.0.0.1\",\"port\":80,\"geolocation\":{\"country\":\"US\"}},\n"
           " {\"proxy\":\"http://45.77.1.2:3128\",\"protocol\":\"http\",\"ip\":\"45.77.1.2\",\"port\":3128,\"geolocation\":{\"country\":\"unknown\"}},\n"
           " {\"proxy\":\"http://46.1.1.1:8080\",\"geolocation\":null},\n"
           " {\"proxy\":\"http://5.6.7.8:80\",\"geolocation\":{\"country\":\"ES\"}}]";
}

std::string GeonodeJson() {
    return "{\"data\":[{\"_id\":\"x\",\"ip\":\"45.77.1.2\",\"port\":\"8080\",\"protocols\":[\"http\"],\"country\":\"FR\",\"anonymityLevel\":\"elite\",\"upTime\":99.5,\"latency\":100},"
           "{\"ip\":\"46.1.1.1\",\"port\":3128,\"protocols\":[\"socks4\",\"socks5\"],\"country\":\"DE\"},"
           "{\"ip\":\"47.1.1.1\",\"port\":\"8888\",\"protocols\":[\"https\",\"http\"],\"country\":\"BR\"},"
           "{\"ip\":\"127.0.0.1\",\"port\":\"80\",\"protocols\":[\"http\"]},{\"ip\":\"example.com\",\"port\":\"80\"},{\"ip\":\"48.1.1.1\"}],"
           "\"total\":6,\"page\":1,\"limit\":100}";
}

const char kMixedList[] =
    "\xEF\xBB\xBF" "# Free proxy list\r\n"
    "// updated daily\r\n"
    "\r\n"
    "5.6.7.8:80\r\n"
    "http://9.9.9.9:8080\r\n"
    "   45.77.1.2:3128   \r\n"
    "46.1.1.1\t8888\r\n"
    "47.1.1.1 8118 US elite\r\n"
    "socks5://48.1.1.1:1080\r\n"
    "49.1.1.1:3128:Germany\r\n"
    "10.0.0.1:8080\r\n"
    "bad line\r\n"
    "50.1.1.1:80 # comment\r\n"
    "5.6.7.8:80\r\n";

void TestParseFormats() {
    Phase("parse: formats");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(false);
    const Protocol H = Protocol::Http, S = Protocol::Https, S4 = Protocol::Socks4, S5 = Protocol::Socks5;
    struct Accepted {
        const char* text;
        const wchar_t* address;
        const wchar_t* country;
        Protocol protocol;
    };
    const Accepted accepted[] = {
        {"5.6.7.8:80", L"5.6.7.8:80", L"", H},
        {"  5.6.7.8:80 \t ", L"5.6.7.8:80", L"", H},
        {"5.6.7.8:80\r\n", L"5.6.7.8:80", L"", H},
        {"http://5.6.7.8:8080", L"5.6.7.8:8080", L"", H},
        {"HTTP://5.6.7.8:8080", L"5.6.7.8:8080", L"", H},
        {"http://5.6.7.8:8080/", L"5.6.7.8:8080", L"", H},
        {"https://5.6.7.8:8443", L"5.6.7.8:8443", L"", S},
        {"socks4://5.6.7.8:1080", L"5.6.7.8:1080", L"", S4},
        {"socks4a://5.6.7.8:1080", L"5.6.7.8:1080", L"", S4},
        {"socks5://5.6.7.8:1080", L"5.6.7.8:1080", L"", S5},
        {"SOCKS5h://5.6.7.8:1080", L"5.6.7.8:1080", L"", S5},
        {"5.6.7.8:3128:France", L"5.6.7.8:3128", L"FR", H},
        {"5.6.7.8:3128:United States", L"5.6.7.8:3128", L"US", H},
        {"5.6.7.8:3128:Germany\r\n", L"5.6.7.8:3128", L"DE", H},
        {"5.6.7.8:3128:Narnia", L"5.6.7.8:3128", L"Narnia", H},
        {"5.6.7.8:3128:", L"5.6.7.8:3128", L"", H},
        {"5.6.7.8:3128:12345", L"5.6.7.8:3128", L"", H},
        {"5.6.7.8:3128:Unknown", L"5.6.7.8:3128", L"", H},
        {"5.6.7.8\t3128", L"5.6.7.8:3128", L"", H},
        {"5.6.7.8 3128", L"5.6.7.8:3128", L"", H},
        {"5.6.7.8   3128   FR   elite", L"5.6.7.8:3128", L"FR", H},
        {"5.6.7.8:3128 DE", L"5.6.7.8:3128", L"DE", H},
        {"5.6.7.8:3128,US,elite,12ms", L"5.6.7.8:3128", L"US", H},
        {"5.6.7.8:3128 FR-H-S+", L"5.6.7.8:3128", L"FR", H},
        {"5.6.7.8:3128 elite", L"5.6.7.8:3128", L"", H},
        {"5.6.7.8:080", L"5.6.7.8:80", L"", H},
        {"5.6.7.8:80 # note", L"5.6.7.8:80", L"", H},
        {"5.6.7.8:80 // note", L"5.6.7.8:80", L"", H},
        {"5.6.7.8:80#note", L"5.6.7.8:80", L"", H},
        {"5.6.7.8:80\t\t\t", L"5.6.7.8:80", L"", H},
        {"\xEF\xBB\xBF" "5.6.7.8:80", L"5.6.7.8:80", L"", H},
        {"\r\n\r\n5.6.7.8:80\r\n\r\n", L"5.6.7.8:80", L"", H},
    };
    for (const Accepted& a : accepted) {
        const std::vector<Candidate> list = proxy::ParseList(a.text);
        Check(list.size() == 1 && list[0].address == a.address && list[0].country == a.country && list[0].protocol == a.protocol,
              std::string("ParseList accepts: ") + Escape(a.text));
    }
    const char* const rejected[] = {
        "256.1.1.1:80", "1.2.3:80", "1.2.3.4.5:80", "01.2.3.4:80", "1.02.3.4:80", "1.2.3.04:80", "1.2.3.004:80", "0x7f.0.0.1:80", "0x7f.1:80",
        "127.1:80", "2130706433:80", "017700000001:80", "010.1.1.1:80", "1.2.3.4:0", "1.2.3.4:65536", "1.2.3.4:99999", "1.2.3.4:123456",
        "1.2.3.4:-1", "1.2.3.4:", "1.2.3.4", "1.2.3.4:abc", "[::1]:80", "::1", "[2001:db8::1]:80", "2001:4860:4860::8888", "example.com:80",
        "proxy.example.com:8080", "localhost:8080", "http://localhost:80", "http://[::1]:80", "1.2.3.4:80junk", "1.2.3.4 :80", ".1.2.3.4:80",
        "1..2.3:80", "1.2.3.4.:80", "1.2.3.4:80@5.6.7.8:80", "http://user:pw@1.2.3.4:80", "ftp://1.2.3.4:21", "javascript://1.2.3.4:80",
        "1.2.3.4/24:80", "+1.2.3.4:80", "-1.2.3.4:80", "\xEF\xBC\x91.\xEF\xBC\x92.\xEF\xBC\x93.\xEF\xBC\x94:80", "1.2.3.4:\xD9\xA8\xD9\xA0",
        "# 5.6.7.8:80", "// 5.6.7.8:80", "; 5.6.7.8:80", "   # 5.6.7.8:80", "bad line", "", "\n\n\n", ":", ":::", "::::80",
    };
    for (const char* text : rejected) Check(proxy::ParseList(text).empty(), std::string("ParseList rejects: ") + Escape(text));

    // reserved ranges: inside (first, middle, last) refused, the neighbours outside accepted
    struct Reserved {
        const char* name;
        const char* inside[3];
        const char* outside[2];
    };
    const Reserved reserved[] = {
        {"0/8", {"0.0.0.0", "0.1.2.3", "0.255.255.255"}, {"1.0.0.1", nullptr}},
        {"10/8", {"10.0.0.0", "10.1.2.3", "10.255.255.255"}, {"9.255.255.255", "11.0.0.0"}},
        {"100.64/10", {"100.64.0.0", "100.100.100.100", "100.127.255.255"}, {"100.63.255.255", "100.128.0.0"}},
        {"127/8", {"127.0.0.1", "127.1.2.3", "127.255.255.255"}, {"126.255.255.255", "128.0.0.0"}},
        {"169.254/16", {"169.254.0.0", "169.254.169.254", "169.254.255.255"}, {"169.253.255.255", "169.255.0.0"}},
        {"172.16/12", {"172.16.0.0", "172.20.1.1", "172.31.255.255"}, {"172.15.255.255", "172.32.0.0"}},
        {"192.0.0/24", {"192.0.0.0", "192.0.0.8", "192.0.0.255"}, {"191.255.255.255", "192.0.1.0"}},
        {"192.0.2/24", {"192.0.2.0", "192.0.2.77", "192.0.2.255"}, {"192.0.1.255", "192.0.3.0"}},
        {"192.168/16", {"192.168.0.0", "192.168.1.1", "192.168.255.255"}, {"192.167.255.255", "192.169.0.0"}},
        {"198.18/15", {"198.18.0.0", "198.19.1.1", "198.19.255.255"}, {"198.17.255.255", "198.20.0.0"}},
        {"198.51.100/24", {"198.51.100.0", "198.51.100.9", "198.51.100.255"}, {"198.51.99.255", "198.51.101.0"}},
        {"203.0.113/24", {"203.0.113.0", "203.0.113.9", "203.0.113.255"}, {"203.0.112.255", "203.0.114.0"}},
        {"224/4", {"224.0.0.0", "230.1.2.3", "239.255.255.255"}, {"223.255.255.255", nullptr}},
        {"240/4", {"240.0.0.0", "250.1.2.3", "255.255.255.255"}, {nullptr, nullptr}},
    };
    for (const Reserved& r : reserved) {
        bool refused = true, kept = true;
        for (const char* inside : r.inside) refused = refused && proxy::ParseList(std::string(inside) + ":8080").empty();
        for (const char* outside : r.outside)
            if (outside) kept = kept && Addresses(proxy::ParseList(std::string(outside) + ":8080")) == std::vector<std::wstring>{W(outside) + L":8080"};
        Check(refused, std::string("ParseList refuses the range ") + r.name);
        Check(kept, std::string("ParseList keeps the neighbours of ") + r.name);
    }

    // ports
    for (const unsigned port : {21u, 22u, 23u, 25u, 53u, 110u, 111u, 135u, 137u, 138u, 139u, 143u, 445u, 465u, 587u, 993u, 995u, 1433u, 2049u, 3306u, 3389u, 5432u, 5900u, 6379u, 27017u})
        Check(proxy::ParseList("5.6.7.8:" + std::to_string(port)).empty(), "ParseList refuses the service port " + std::to_string(port));
    for (const unsigned port : {1u, 80u, 81u, 443u, 1080u, 3128u, 3129u, 8000u, 8008u, 8080u, 8081u, 8118u, 8443u, 8888u, 9090u, 9999u, 10000u, 55443u, 65535u})
        Check(Addresses(proxy::ParseList("5.6.7.8:" + std::to_string(port))) == std::vector<std::wstring>{L"5.6.7.8:" + std::to_wstring(port)},
              "ParseList accepts the port " + std::to_string(port));

    // a whole list in every line ending, merged and ordered
    const std::vector<std::wstring> expected = {L"5.6.7.8:80",     L"9.9.9.9:8080",  L"45.77.1.2:3128", L"46.1.1.1:8888",
                                                L"47.1.1.1:8118", L"48.1.1.1:1080", L"49.1.1.1:3128",  L"50.1.1.1:80"};
    const std::string crlf = kMixedList;
    const std::string lf = ReplaceAll(crlf, "\r\n", "\n");
    const std::string cr = ReplaceAll(crlf, "\r\n", "\r");
    const std::string mixedEndings = ReplaceAll(crlf, "\r\n", "\n\r");
    for (const std::string* text : {&crlf, &lf, &cr}) {
        const std::vector<Candidate> list = proxy::ParseList(*text);
        Check(Addresses(list) == expected, "ParseList: a mixed list in every line ending");
        const Candidate* us = FindCandidate(list, L"47.1.1.1:8118");
        const Candidate* de = FindCandidate(list, L"49.1.1.1:3128");
        const Candidate* socks = FindCandidate(list, L"48.1.1.1:1080");
        Check(us && us->country == L"US" && de && de->country == L"DE" && socks && socks->protocol == Protocol::Socks5, "ParseList: countries and the SOCKS flag of a mixed list");
    }
    Check(Addresses(proxy::ParseList(mixedEndings)) == expected, "ParseList: LF followed by CR as a line ending");
    Check(Addresses(proxy::ParseList(Utf16Text(lf, true))) == expected, "ParseList: UTF-16 little endian with a BOM");
    Check(Addresses(proxy::ParseList(Utf16Text(lf, false))) == expected, "ParseList: UTF-16 big endian with a BOM");
    Check(proxy::ParseList("\xFF\xFE").empty() && proxy::ParseList("\xFF").empty() && proxy::ParseList("\xFE\xFF" "1").empty(), "ParseList: truncated BOMs");

    // duplicates and countries
    {
        const auto list = proxy::ParseList("5.6.7.8:80\nhttp://5.6.7.8:80\n5.6.7.8:80:France\n5.6.7.8:80:Germany\n5.6.7.8:8080:Spain\n9.9.9.9:80:Germany\n9.9.9.9:80:France\n");
        Check(Addresses(list) == std::vector<std::wstring>({L"5.6.7.8:80", L"5.6.7.8:8080", L"9.9.9.9:80"}), "ParseList: duplicates are merged by ip:port");
        Check(list.size() == 3 && list[0].country == L"FR" && list[1].country == L"ES" && list[2].country == L"DE",
              "ParseList: the first country seen wins (an empty one is filled)");
    }
    {
        std::string many;
        for (unsigned i = 0; i < 10; ++i) many += Quad(PublicIp(i)) + ":8080\n";
        const std::vector<Candidate> all = proxy::ParseList(many);
        Check(proxy::ParseList(many, 3).size() == 3 && proxy::ParseList(many, 0).empty() && all.size() == 10, "ParseList: the limit is honored");
        Check(Addresses(proxy::ParseList(many, 3)) == Addresses(std::vector<Candidate>(all.begin(), all.begin() + 3)), "ParseList: the limit keeps the first candidates");
    }

    // JSON
    {
        const auto list = proxy::ParseList(ProxiflyJson());
        Check(Addresses(list) == std::vector<std::wstring>({L"5.6.7.8:80", L"9.9.9.9:1080", L"45.77.1.2:3128", L"46.1.1.1:8080"}), "ParseList: proxifly JSON");
        Check(list.size() == 4 && list[0].country == L"FR" && list[0].protocol == H && list[1].country == L"DE" && list[1].protocol == S5 && list[2].country.empty() &&
                  list[3].country.empty(),
              "ParseList: proxifly JSON countries and protocols");
    }
    {
        const auto list = proxy::ParseList(GeonodeJson());
        Check(Addresses(list) == std::vector<std::wstring>({L"45.77.1.2:8080", L"46.1.1.1:3128", L"47.1.1.1:8888"}), "ParseList: geonode JSON (string and number ports)");
        Check(list.size() == 3 && list[0].country == L"FR" && list[0].protocol == H && list[1].country == L"DE" && list[1].protocol != H && list[2].country == L"BR" &&
                  list[2].protocol == H,
              "ParseList: geonode JSON countries and protocols");
        Check(Addresses(proxy::ParseList("  \r\n" + GeonodeJson())).size() == 3, "ParseList: JSON after blank lines");
        Check(Addresses(proxy::ParseList("\xEF\xBB\xBF" + GeonodeJson())).size() == 3, "ParseList: JSON after a BOM");
    }
    {
        const std::string cut = "[{\"proxy\":\"http://5.6.7.8:80\"},{\"proxy\":\"http://9.9.9.9:8";
        Check(Addresses(proxy::ParseList(cut)) == std::vector<std::wstring>{L"5.6.7.8:80"}, "ParseList: truncated JSON keeps the complete records");
        Check(proxy::ParseList("[").empty() && proxy::ParseList("{").empty() && proxy::ParseList("[]").empty() && proxy::ParseList("{\"data\":[]}").empty() && proxy::ParseList("[1,2,3]").empty() &&
                  proxy::ParseList("[{\"a\":1}]").empty() && proxy::ParseList("[{\"proxy\":5}]").empty() && proxy::ParseList("[null,true,\"x\"]").empty(),
              "ParseList: JSON without records");
        Check(Addresses(proxy::ParseList("[\n5.6.7.8:80\n9.9.9.9:80\n]")) == std::vector<std::wstring>({L"5.6.7.8:80", L"9.9.9.9:80"}), "ParseList: a text list that starts with a bracket");
        Check(Addresses(proxy::ParseList("[{\"proxy\":\"5.6.7.8:80\"}")) == std::vector<std::wstring>{L"5.6.7.8:80"}, "ParseList: a record without scheme");
        const auto odd = proxy::ParseList("[{\"proxy\":\"http://5.6.7.8:80\",\"geolocation\":{\"country\":\"Na\\u0009r\\nnia\"}},{\"proxy\":\"http://9.9.9.9:80\",\"country\":\"x\\u0001y\"}]");
        Check(odd.size() == 2 && ValidList(odd, 2), "ParseList: control characters of a hostile country never reach the pool");
        std::string strings = "[{\"proxy\":\"http://5.6.7.8:80\",\"note\":\"";
        strings += "\\\"}{[,\\\\";
        strings += "\"},{\"proxy\":\"http://9.9.9.9:80\"}]";
        Check(Addresses(proxy::ParseList(strings)).size() == 2, "ParseList: braces and quotes inside JSON strings");
    }

    // the loopback range only exists for tests
    net::AllowPrivateProxyTargetsForTests(true);
    Check(Addresses(proxy::ParseList("127.0.0.1:8080\n10.0.0.1:8080\n127.0.0.1:25\n192.168.0.1:80\n")) == std::vector<std::wstring>{L"127.0.0.1:8080"},
          "ParseList: only loopback is let in by the test switch, and not on a service port");
    Check(proxy::IsValidAddress(L"127.0.0.1:8080") && !proxy::IsValidAddress(L"10.0.0.1:8080"), "IsValidAddress: the test switch");
    net::AllowPrivateProxyTargetsForTests(false);
    Check(!proxy::IsValidAddress(L"127.0.0.1:8080"), "IsValidAddress: loopback is refused by default");

    const wchar_t* const goodAddress[] = {L"5.6.7.8:80", L"45.77.1.2:65535", L"9.9.9.9:1", L"203.0.114.7:8080"};
    for (const wchar_t* a : goodAddress) Check(proxy::IsValidAddress(a), "IsValidAddress accepts " + N(a));
    const wchar_t* const badAddress[] = {L"",          L"5.6.7.8",        L"5.6.7.8:",       L"5.6.7.8:0",   L"5.6.7.8:080",    L"5.6.7.8:80 ", L" 5.6.7.8:80", L"05.6.7.8:80",
                                         L"10.0.0.1:80", L"127.0.0.1:80", L"example.com:80", L"[::1]:80",    L"5.6.7.8:80\n",   L"5.6.7.8:25",  L"5.6.7.8:65536", L"http://5.6.7.8:80",
                                         L"5.6.7.8:80:FR", L"5.6.7.8:80\u00E9", L"\uFF15.6.7.8:80", L"1.2.3.4:80@5.6.7.8:80", L"169.254.169.254:80"};
    for (const wchar_t* a : badAddress) Check(!proxy::IsValidAddress(a), "IsValidAddress refuses " + Escape(N(a)));
    Check(!proxy::IsValidAddress(std::wstring(5000, L'1')) && !proxy::IsValidAddress(std::wstring(L"5.6.7.8:80\0", 11)), "IsValidAddress: long and NUL-terminated strings");
}

void TestParseHostile() {
    Phase("parse: hostile input");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(false);
    const auto verdict = [](const char* name, const std::string& text, size_t expectMin, size_t expectMax, ULONGLONG limitMs = 8000) {
        const Timed t = TimedParse(text);
        Check(t.ms < limitMs && ValidList(t.list, proxy::kMaxCandidates) && t.list.size() >= expectMin && t.list.size() <= expectMax,
              std::string("hostile: ") + name + " (" + std::to_string(t.ms) + " ms, " + std::to_string(t.list.size()) + " candidates)");
        return t;
    };

    {
        Rng rng(7);
        std::string junk(50u << 20, '\0');
        for (size_t i = 0; i + 8 <= junk.size(); i += 8) {
            const uint64_t v = rng.Next();
            std::memcpy(&junk[i], &v, 8);
        }
        verdict("50 MB of random bytes", junk, 0, 0);
        junk[0] = '[';
        verdict("50 MB of random bytes after a bracket", junk, 0, 0);
        junk[0] = '{';
        verdict("50 MB of random bytes after a brace", junk, 0, 0);
    }
    {
        std::string line;
        while (line.size() < (50u << 20)) line += "999.999.999.999:80 junk\n";
        verdict("50 MB of invalid lines", line, 0, 0);
    }
    verdict("50 MB without a line break", std::string(50u << 20, '1'), 0, 0);
    verdict("10 MB of blanks and one address", std::string(10u << 20, ' ') + "5.6.7.8:80", 0, 1);
    {
        std::string same;
        for (int i = 0; i < 1000000; ++i) same += "8.8.8.8:3128\n";
        verdict("a million times the same address", same, 1, 1);
    }
    {
        std::string distinct;
        distinct.reserve(24u << 20);
        for (uint32_t i = 0; i < 1000000; ++i) distinct += Quad(PublicIp(i)) + ":8080\n";
        const Timed t = verdict("a million distinct addresses", distinct, proxy::kMaxCandidates, proxy::kMaxCandidates);
        Check(t.list.size() == proxy::kMaxCandidates, "hostile: the candidates are capped at 20000");
    }
    verdict("a million brackets", std::string(1000000, '['), 0, 0);
    verdict("a million braces", std::string(1000000, '{'), 0, 0);
    verdict("a million quotes", std::string(1000000, '"'), 0, 0);
    verdict("a million backslashes in a string", "[{\"proxy\":\"" + std::string(1000000, '\\'), 0, 0);
    verdict("100000 empty objects in an array", "[" + [] { std::string s; for (int i = 0; i < 100000; ++i) s += "{},"; return s; }() + "{\"proxy\":\"5.6.7.8:80\"}]", 1, 1);
    verdict("brackets nested 200000 deep around a record", std::string(200000, '[') + "{\"proxy\":\"5.6.7.8:80\"}" + std::string(200000, ']'), 0, 0);
    verdict("brackets nested 50 deep around a record", std::string(50, '[') + "{\"proxy\":\"5.6.7.8:80\"}" + std::string(50, ']'), 1, 1);
    {
        std::string nested;
        for (int i = 0; i < 100000; ++i) nested += "{\"a\":";
        verdict("objects nested 100000 deep", nested, 0, 0);
        std::string openRecords = "[";
        for (int i = 0; i < 100000; ++i) openRecords += "{\"a\":[";
        verdict("100000 unfinished records", openRecords, 0, 0);
    }
    {
        std::string records = "[";
        for (uint32_t i = 0; i < 500000; ++i) records += "{\"proxy\":\"http://" + Quad(PublicIp(i)) + ":8080\"},";
        records += "{}]";
        const Timed t = verdict("500000 JSON records", records, proxy::kMaxCandidates, proxy::kMaxCandidates);
        (void)t;
        std::string refused = "[";
        for (int i = 0; i < 500000; ++i) refused += "{\"proxy\":\"http://10.0.0.1:80\"},";
        refused += "{\"proxy\":\"http://5.6.7.8:80\"}]";
        verdict("500000 refused JSON records", refused, 0, 1);
    }
    verdict("a 20 KB JSON record", "[{\"proxy\":\"5.6.7.8:80\",\"pad\":\"" + std::string(20000, 'x') + "\"},{\"proxy\":\"9.9.9.9:80\"}]", 0, 2);
    verdict("a 3 MB JSON string", "[{\"proxy\":\"5.6.7.8:80\",\"pad\":\"" + std::string(3u << 20, 'x'), 0, 1);
    verdict("a million NUL bytes", std::string(1000000, '\0'), 0, 0);
    verdict("addresses between NULs", std::string("\0", 1) + "5.6.7.8:80" + std::string("\0\0\0", 3) + "\n9.9.9.9:80\n", 0, 2);
    {
        std::string wide = "5.6.7.8" + std::string(1000000, ' ') + "80";
        verdict("a million separators in a line", wide, 0, 1);
        std::string digits = "5.6.7.8:" + std::string(1000000, '8');
        verdict("a million digits in a port", digits, 0, 0);
        std::string dots = std::string(1000000, '.');
        verdict("a million dots", dots, 0, 0);
        std::string colons = "5.6.7.8:80" + std::string(1000000, ':');
        verdict("a million colons after an address", colons, 0, 1);
        std::string comments = std::string(1000000, '#') + "\n5.6.7.8:80\n";
        verdict("a million comment marks", comments, 1, 1);
        std::string slashes = "// " + std::string(2000000, '/') + "\n5.6.7.8:80\n";
        verdict("two million slashes", slashes, 1, 1);
    }

    // seeded mutations of every format: the invariants hold, the result is stable, nothing is slow
    const std::vector<std::string> corpus = {kMixedList, ProxiflyJson(), GeonodeJson(), "5.6.7.8:80\n9.9.9.9:8080:France\nsocks5://45.77.1.2:1080\n", "[{\"proxy\":\"http://5.6.7.8:80\",\"geolocation\":{\"country\":\"FR\"}}]",
                                             "5.6.7.8\t3128\t US \t elite\r\n46.1.1.1 8888 DE\r\n"};
    Rng rng(0xC0FFEE);
    int invalid = 0, unstable = 0;
    ULONGLONG slowest = 0;
    std::string firstInvalid, firstUnstable;
    for (int i = 0; i < 6000; ++i) {
        const std::string text = Mutate(corpus[rng.Below(corpus.size())], rng);
        const size_t limit = rng.Below(4) == 0 ? 1 + rng.Below(5) : proxy::kMaxCandidates;
        const Timed t = TimedParse(text, limit);
        slowest = std::max(slowest, t.ms);
        if (!ValidList(t.list, limit)) {
            if (!invalid++) firstInvalid = Escape(text);
            continue;
        }
        if (Addresses(proxy::ParseList(JoinAddresses(Addresses(t.list)))) != Addresses(t.list)) {
            if (!unstable++) firstUnstable = Escape(text);
        }
    }
    Check(invalid == 0, "fuzz: every mutated list satisfies the invariants " + firstInvalid);
    Check(unstable == 0, "fuzz: the addresses of a result parse back to themselves " + firstUnstable);
    Check(slowest < 500, "fuzz: no mutated list is slow (" + std::to_string(slowest) + " ms)");
}

// ---- The pool: helpers ---------------------------------------------------------------------------------------------
using Failure = proxy::TestResult::Failure;

ULONGLONG UnixNow() { return static_cast<ULONGLONG>(std::time(nullptr)); }

std::string ReadText(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteText(const fs::path& file, const std::string& text) {
    std::error_code ignored;
    fs::create_directories(file.parent_path(), ignored);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

bool Exists(const fs::path& file) {
    std::error_code ignored;
    return fs::exists(file, ignored);
}

proxy::Source MakeSource(const std::string& name, const std::wstring& url, const wchar_t* country = L"") { return {W(name), url, country}; }

struct Checked {
    HRESULT hr = E_FAIL;
    proxy::TestResult result;
    ULONGLONG ms = 0;
};

Checked RunCheck(const std::wstring& address, const proxy::TestOptions& options) {
    Checked out;
    const ULONGLONG start = Now();
    out.hr = proxy::TestProxy(address, options, out.result);
    out.ms = Now() - start;
    return out;
}

// Short time-outs, and an https check that goes through plain http (the fake proxies answer 204 for gstatic): no tunnel.
proxy::RefreshOptions QuickRefresh() {
    proxy::RefreshOptions options;
    options.test.connectTimeoutMs = 1500;
    options.test.totalTimeoutMs = 3000;
    options.test.httpsUrl = L"http://www.gstatic.com/generate_204";
    return options;
}

// ---- The opt-in --------------------------------------------------------------------------------------------------
void TestPoolGate(Origin& origin) {
    Phase("pool: opt-in gate");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    FakeProxy good;
    origin.Set("/gate-list.txt", "text/plain", N(good.Address()) + "\n");
    proxy::SetSourcesForTests(std::vector<proxy::Source>{MakeSource("gate", origin.DirectUrl("/gate-list.txt"))});
    SetPool({good.Address()});
    const size_t hits = origin.Hits("/gate-list.txt");

    proxy::SetEnabledForTests(false);
    Check(!proxy::Enabled(), "gate: the override switches the option off");
    proxy::RefreshResult refreshed;
    Check(proxy::Refresh(QuickRefresh(), refreshed) == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED), "gate: Refresh is refused when the option is off");
    Check(origin.Hits("/gate-list.txt") == hits && refreshed.sources.empty() && refreshed.tested == 0, "gate: a refused Refresh does not even read the lists");
    const Checked refused = RunCheck(good.Address(), proxy::TestOptions{});
    Check(refused.hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) && refused.result.failure == Failure::Disabled && !refused.result.working,
          "gate: TestProxy is refused when the option is off");
    Check(!proxy::Pick(L"", {}).has_value(), "gate: Pick returns nothing when the option is off");
    Check(good.Connections() == 0, "gate: nothing reached the proxy while the option was off");
    Check(proxy::Count() == 1 && proxy::Working().size() == 1, "gate: the pool itself (public addresses only) stays readable");

    proxy::SetEnabledForTests(true);
    Check(proxy::Pick(L"", {}).has_value(), "gate: Pick works when the option is on");
    Check(SUCCEEDED(proxy::Refresh(QuickRefresh(), refreshed)) && origin.Hits("/gate-list.txt") == hits + 1, "gate: Refresh works when the option is on");
    Check(RunCheck(good.Address(), QuickRefresh().test).result.working, "gate: TestProxy works when the option is on");
}

constexpr wchar_t kPlayerKey[] = L"Software\\MaximusAudio\\Player";
constexpr wchar_t kEnabledValue[] = L"ProxyFallback";

DWORD ReadFlag(HKEY root, bool& present) {
    DWORD value = 0, size = sizeof(value);
    present = RegGetValueW(root, kPlayerKey, kEnabledValue, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS;
    return value;
}

void TestPoolRegistry() {
    Phase("pool: registry opt-in");
    ResetState();
    bool realPresent = false;
    const DWORD realValue = ReadFlag(HKEY_CURRENT_USER, realPresent);
    {
        PrivateHive user;
        const bool ready = user.Open(L"proxy") != nullptr && RegOverridePredefKey(HKEY_CURRENT_USER, user.Root()) == ERROR_SUCCESS;
        Check(ready, "registry: the private registry hive could not be set up");
        if (ready) {
            proxy::SetEnabledForTests(std::nullopt);
            bool present = true;
            ReadFlag(user.Root(), present);
            Check(!present && !proxy::Enabled(), "registry: the option is off by default");
            proxy::SetEnabled(true);
            Check(ReadFlag(user.Root(), present) == 1 && present && proxy::Enabled(), "registry: SetEnabled(true) writes the DWORD ProxyFallback = 1");
            proxy::SetEnabled(false);
            Check(ReadFlag(user.Root(), present) == 0 && present && !proxy::Enabled(), "registry: SetEnabled(false) writes the DWORD ProxyFallback = 0");
            const DWORD two = 2;
            RegSetKeyValueW(HKEY_CURRENT_USER, kPlayerKey, kEnabledValue, REG_DWORD, &two, sizeof(two));
            Check(!proxy::Enabled(), "registry: any DWORD but 1 means off");
            const wchar_t text[] = L"1";
            RegSetKeyValueW(HKEY_CURRENT_USER, kPlayerKey, kEnabledValue, REG_SZ, text, sizeof(text));
            Check(!proxy::Enabled(), "registry: a text value is not the option");
            proxy::SetEnabled(true);
            proxy::SetEnabledForTests(false);
            Check(!proxy::Enabled(), "registry: the override of the tests wins over a registry value that says on");
            proxy::SetEnabledForTests(std::nullopt);
            Check(proxy::Enabled(), "registry: without the override the registry decides");
            proxy::RefreshResult refreshed;
            proxy::SetEnabled(false);
            Check(proxy::Refresh(QuickRefresh(), refreshed) == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED), "registry: Refresh follows the registry option");
            Check(relay::Open(L"http://stream.test/live.mp3", L"", nullptr).empty() && !relay::Running(), "registry: the relay follows the registry option too");
        }
        RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
    }
    bool presentNow = false;
    const DWORD valueNow = ReadFlag(HKEY_CURRENT_USER, presentNow);
    Check(presentNow == realPresent && valueNow == realValue, "registry: the real setting was never touched");
    proxy::SetEnabledForTests(true);
}

// ---- The connection budget ---------------------------------------------------------------------------------------
void TestBudget() {
    Phase("pool: connection budget");
    ResetState();
    Check(proxy::kMaxConnections == 16 && proxy::ActiveConnections() == 0, "budget: sixteen permits, none held");
    proxy::PeakConnections(true);
    std::vector<proxy::Permit> held;
    for (size_t i = 0; i < proxy::kMaxConnections; ++i) held.push_back(proxy::AcquirePermit(false, 200));
    Check(std::all_of(held.begin(), held.end(), [](const proxy::Permit& p) { return static_cast<bool>(p); }) && proxy::ActiveConnections() == 16 && proxy::PeakConnections() == 16,
          "budget: sixteen permits can be held");
    {
        const ULONGLONG start = Now();
        proxy::Permit extra = proxy::AcquirePermit(false, 150);
        proxy::Permit extraRelay = proxy::AcquirePermit(true, 150);
        Check(!extra && !extraRelay && Now() - start < 2000 && proxy::ActiveConnections() == 16, "budget: there is no seventeenth permit, for the relay neither");
    }
    {
        net::Cancellation cancel;
        std::thread canceller([&] {
            Sleep(150);
            cancel.Cancel();
        });
        const ULONGLONG start = Now();
        proxy::Permit waiting = proxy::AcquirePermit(false, 20000, &cancel);
        canceller.join();
        Check(!waiting && Now() - start < 3000, "budget: waiting for a permit is cancellable");
    }

    std::atomic<int> sequence{0}, plainOrder{0}, relayOrder{0};
    std::atomic<bool> finish{false};
    std::thread plain([&] {
        proxy::Permit permit = proxy::AcquirePermit(false, 8000);
        if (permit) plainOrder = ++sequence;
        while (!finish) Sleep(5);
    });
    Sleep(200);
    std::thread priority([&] {
        proxy::Permit permit = proxy::AcquirePermit(true, 8000);
        if (permit) relayOrder = ++sequence;
        while (!finish) Sleep(5);
    });
    Sleep(300);
    held.pop_back();
    for (ULONGLONG end = Now() + 3000; Now() < end && sequence == 0;) Sleep(10);
    Sleep(150);
    Check(relayOrder == 1 && plainOrder == 0, "budget: the relay is served before a check that waited longer");
    held.pop_back();
    for (ULONGLONG end = Now() + 3000; Now() < end && plainOrder == 0;) Sleep(10);
    Check(plainOrder == 2, "budget: the check gets the next permit");
    finish = true;
    plain.join();
    priority.join();
    held.clear();
    Check(proxy::ActiveConnections() == 0 && proxy::PeakConnections(true) == 16 && proxy::PeakConnections() == 0, "budget: every permit comes back, the peak is reset on request");

    proxy::Permit a = proxy::AcquirePermit(false, 100);
    proxy::Permit b = std::move(a);
    Check(!a && b && proxy::ActiveConnections() == 1, "budget: a permit moves without being counted twice");
    b.Release();
    b.Release();
    Check(proxy::ActiveConnections() == 0, "budget: releasing twice is harmless");
}

// ---- TestProxy ---------------------------------------------------------------------------------------------------
void TestProxyChecks() {
    Phase("pool: TestProxy");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    proxy::TestOptions options;
    options.connectTimeoutMs = 1500;
    options.totalTimeoutMs = 3000;

    FakeProxy good;
    const Checked plain = RunCheck(good.Address(), options);
    Check(plain.hr == S_OK && plain.result.working && plain.result.failure == Failure::None && plain.result.error == S_OK, "check: a good proxy passes the http check");
    Check(!plain.result.https, "check: a proxy whose tunnel does not carry an https site is kept for plain http (https false)");
    Check(good.Matching("GET http://www.msftconnecttest.com/connecttest.txt HTTP/1.1") == 1, "check: the http check fetches the connect test page through the proxy");
    Check(good.Matching("CONNECT www.gstatic.com:443 HTTP/1.1") >= 1, "check: the https check is a CONNECT to www.gstatic.com");
    const std::string sent = Lower(good.HeadMatching("connecttest.txt"));
    Check(!Has(sent, "cookie") && !Has(sent, "authorization") && !Has(sent, "api-key") && Has(sent, "cache-control: no-cache"), "check: the request carries no credential");

    proxy::TestOptions secure = options;
    secure.httpsUrl = L"http://www.gstatic.com/generate_204";
    const Checked tunnelled = RunCheck(good.Address(), secure);
    Check(tunnelled.hr == S_OK && tunnelled.result.working && tunnelled.result.https && tunnelled.result.status == 204, "check: the expected status of the second check makes the proxy https-capable");
    secure.httpsStatus = 200;
    Check(RunCheck(good.Address(), secure).result.https == false, "check: another status than expected is not a pass");
    const size_t connects = good.Matching("CONNECT");
    proxy::TestOptions plainOnly = options;
    plainOnly.checkHttps = false;
    const Checked noSecond = RunCheck(good.Address(), plainOnly);
    Check(noSecond.hr == S_OK && noSecond.result.working && !noSecond.result.https && good.Matching("CONNECT") == connects, "check: checkHttps=false skips the second request");

    // a proxy that rewrites or injects content
    proxy::TestOptions body = options;
    body.httpBody = "Microsoft Connect Tes";
    Check(RunCheck(good.Address(), body).result.failure == Failure::Body, "check: the body must be exactly the expected text (a prefix is not enough)");
    body.httpBody = "Microsoft Connect Test\n";
    Check(RunCheck(good.Address(), body).result.failure == Failure::Body, "check: the body must be exactly the expected text (more is not enough)");
    proxy::TestOptions captive = options;
    captive.httpUrl = L"http://captive.test/x";
    const Checked portal = RunCheck(good.Address(), captive);
    Check(FAILED(portal.hr) && portal.result.failure == Failure::Body && !portal.result.working, "check: a page injected by the proxy is a failure");

    struct Bad {
        const char* name;
        Mode mode;
        Failure failure;
        DWORD status;
    };
    const Bad bad[] = {
        {"HTML page", Mode::Html, Failure::Body, 200},
        {"wrong body", Mode::WrongBody, Failure::Body, 200},
        {"closes at once", Mode::CloseAtOnce, Failure::Unreachable, 0},
        {"garbage", Mode::Garbage, Failure::Unreachable, 0},
        {"407 with Proxy-Authenticate", Mode::ProxyAuth, Failure::Status, 407},
        {"redirect", Mode::Redirect, Failure::Status, 302},
        {"403", Mode::Forbidden, Failure::Status, 403},
        {"503", Mode::ServerError, Failure::Status, 503},
    };
    for (const Bad& b : bad) {
        FakeProxy p(b.mode);
        const Checked c = RunCheck(p.Address(), options);
        Check(FAILED(c.hr) && c.hr == c.result.error && !c.result.working && !c.result.https && c.result.failure == b.failure && (b.status == 0 || c.result.status == b.status),
              std::string("check: classified as expected: ") + b.name);
        Check(p.Matching("CONNECT") == 0, std::string("check: no https check after a failed http check: ") + b.name);
    }
    {
        FakeProxy stall(Mode::Stall);
        proxy::TestOptions quick = options;
        quick.connectTimeoutMs = 400;
        quick.totalTimeoutMs = 1200;
        const Checked c = RunCheck(stall.Address(), quick);
        Check(FAILED(c.hr) && c.result.failure == Failure::Timeout && c.ms < 3500, "check: a proxy that stalls fails at the total time-out");
    }
    {
        FakeProxy huge(Mode::Huge);
        const Checked c = RunCheck(huge.Address(), options);
        Check(FAILED(c.hr) && !c.result.working && c.ms < 3500, "check: an endless answer is cut off");
    }
    {
        const Checked c = RunCheck(DeadAddress(), options);
        Check(FAILED(c.hr) && c.result.failure == Failure::Unreachable && c.ms < 5000,
              "check: nobody listening is unreachable (failure " + std::to_string(static_cast<int>(c.result.failure)) + ", " + std::to_string(c.ms) + " ms)");
    }
    {
        net::AllowPrivateProxyTargetsForTests(false);
        const size_t before = good.Connections();
        const Checked c = RunCheck(good.Address(), options);
        Check(c.hr == E_INVALIDARG && c.result.failure == Failure::Invalid && good.Connections() == before, "check: a loopback proxy is not a valid address outside the test switch");
        net::AllowPrivateProxyTargetsForTests(true);
    }

    // addresses that are not public proxies are never contacted
    const wchar_t* invalid[] = {L"", L"example.org:8080", L"localhost:8080", L"10.0.0.1:8080", L"192.168.1.1:3128", L"169.254.169.254:80", L"1.2.3.4",
                                L"1.2.3.4:0", L"1.2.3.4:65536", L"1.2.3.4:25", L"http://1.2.3.4:80", L"user@1.2.3.4:80", L"01.2.3.4:80", L"0x7f.0.0.1:80",
                                L"[::1]:80", L"1.2.3.4:80/path", L"1.2.3.4:80 ", L" 1.2.3.4:80", L"1.2.3.4:8o", L"1.2.3.4:080", L"8.8.8.8:80,9.9.9.9:80"};
    for (const wchar_t* address : invalid) {
        const Checked c = RunCheck(address, options);
        Check(c.hr == E_INVALIDARG && c.result.failure == Failure::Invalid && !c.result.working, "check: refused address: " + N(address));
    }
    Check(proxy::ActiveConnections() == 0, "check: no permit is left held");

    // cancellation
    {
        FakeProxy stall(Mode::Stall);
        net::Cancellation cancel;
        proxy::TestOptions slow = options;
        slow.connectTimeoutMs = 20000;
        slow.totalTimeoutMs = 20000;
        slow.cancel = &cancel;
        cancel.CancelAfter(300);
        const Checked c = RunCheck(stall.Address(), slow);
        Check(FAILED(c.hr) && c.result.failure == Failure::Cancelled && c.ms < 2500 && stall.Requests() >= 1, "check: a cancelled check ends within 2 s");
    }

    // the budget
    {
        std::vector<proxy::Permit> held;
        for (size_t i = 0; i < proxy::kMaxConnections; ++i) held.push_back(proxy::AcquirePermit(false, 100));
        const size_t before = good.Connections();
        proxy::TestOptions busy = options;
        busy.totalTimeoutMs = 300;
        const Checked c = RunCheck(good.Address(), busy);
        Check(c.hr == HRESULT_FROM_WIN32(ERROR_BUSY) && c.result.failure == Failure::Busy && c.ms < 2500 && good.Connections() == before, "check: without a free permit nothing is sent");
        held.clear();
        Check(RunCheck(good.Address(), options).result.working, "check: it works again once the permits are back");
    }

    // only the two checks ever reach a proxy
    bool onlyChecks = true;
    for (const std::string& line : good.Lines())
        onlyChecks = onlyChecks && (line == "GET http://www.msftconnecttest.com/connecttest.txt HTTP/1.1" || line == "GET http://www.gstatic.com/generate_204 HTTP/1.1" ||
                                    line == "CONNECT www.gstatic.com:443 HTTP/1.1" || line == "GET http://captive.test/x HTTP/1.1");
    Check(onlyChecks, "check: the proxy saw nothing but the check requests");
}

// ---- Refresh -----------------------------------------------------------------------------------------------------
bool OnlyChecks(const FakeProxy& p) {
    for (const std::string& line : p.Lines()) {
        const bool check = line.rfind("GET http://www.msftconnecttest.com/connecttest.txt HTTP/1.1", 0) == 0 ||
                           line.rfind("GET http://www.gstatic.com/generate_204 HTTP/1.1", 0) == 0 || line.rfind("CONNECT www.gstatic.com:443 HTTP/1.1", 0) == 0;
        if (!check) return false;
    }
    return true;
}

bool SameProxy(const proxy::Proxy& a, const proxy::Proxy& b) {
    return a.address == b.address && a.country == b.country && a.https == b.https && a.latencyMs == b.latencyMs && a.checkedAt == b.checkedAt && a.failures == b.failures;
}

std::string Describe(const proxy::RefreshResult& r) {
    return "candidates " + std::to_string(r.candidates) + ", tested " + std::to_string(r.tested) + ", working " + std::to_string(r.working) + ", https " + std::to_string(r.https) +
           ", kept " + std::to_string(r.kept) + ", " + std::to_string(r.milliseconds) + " ms" + (r.cancelled ? ", cancelled" : "") + (r.timedOut ? ", timed out" : "") +
           (r.listsFromCache ? ", lists from the cache" : "");
}

std::map<std::wstring, proxy::Proxy> ByAddress(const std::vector<proxy::Proxy>& list) {
    std::map<std::wstring, proxy::Proxy> map;
    for (const proxy::Proxy& p : list) map[p.address] = p;
    return map;
}

size_t Lines(const std::string& text) { return static_cast<size_t>(std::count(text.begin(), text.end(), '\n')); }

void TestSourceTable() {
    Phase("pool: source table");
    ResetState();
    const std::map<std::wstring, std::wstring> expected = {
        {L"proxifly", L"https://raw.githubusercontent.com/proxifly/free-proxy-list/main/proxies/protocols/http/data.txt"},
        {L"proxifly-json", L"https://raw.githubusercontent.com/proxifly/free-proxy-list/main/proxies/all/data.json"},
        {L"TheSpeedX", L"https://raw.githubusercontent.com/TheSpeedX/PROXY-List/master/http.txt"},
        {L"monosans", L"https://raw.githubusercontent.com/monosans/proxy-list/main/proxies/http.txt"},
        {L"vakhov", L"https://raw.githubusercontent.com/vakhov/fresh-proxy-list/master/http.txt"},
        {L"hideip.me", L"https://raw.githubusercontent.com/zloi-user/hideip.me/main/http.txt"},
        {L"ProxyScrape", L"https://api.proxyscrape.com/v4/free-proxy-list/get?request=display_proxies&protocol=http&proxy_format=ipport&format=text&timeout=5000"},
        {L"geonode", L"https://proxylist.geonode.com/api/proxy-list?limit=100&page=1&sort_by=lastChecked&sort_type=desc&protocols=http"},
    };
    const std::vector<proxy::Source> sources = proxy::DefaultSources();
    Check(sources.size() == expected.size(), "sources: the built-in table holds the eight public sources");
    for (const proxy::Source& s : sources) {
        const auto found = expected.find(s.name);
        Check(found != expected.end() && found->second == s.url && s.country.empty(), "sources: " + N(s.name));
    }
    const std::vector<proxy::Source> french = proxy::DefaultSources(L"FR");
    Check(french.size() == expected.size() + 1 && french.front().name == L"proxifly-FR" && french.front().country == L"FR" &&
              french.front().url == L"https://raw.githubusercontent.com/proxifly/free-proxy-list/main/proxies/countries/FR/data.txt",
          "sources: a preferred country adds the proxifly list of that country");
    Check(proxy::DefaultSources(L"de").front().url == L"https://raw.githubusercontent.com/proxifly/free-proxy-list/main/proxies/countries/DE/data.txt", "sources: the country is upper-cased");
    for (const wchar_t* country : {L"", L"F", L"FRA", L"France", L"1A", L"..", L"../", L"F/", L"\\x", L"F\x00E9", L"F R"})
        Check(proxy::DefaultSources(country).size() == expected.size(), "sources: an invalid country adds nothing: " + N(country));

    proxy::SetSourcesForTests(std::vector<proxy::Source>{});
    proxy::RefreshResult none;
    Check(proxy::Refresh(QuickRefresh(), none) == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && none.sources.empty() && none.candidates == 0, "sources: the table is replaceable (here: no source, no candidate)");
}

void TestRefreshLists(Origin& origin) {
    Phase("pool: refresh");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    FakeProxy good1, good2, good3, html(Mode::Html), wrong(Mode::WrongBody), closed(Mode::CloseAtOnce), gone(Mode::CloseAtOnce), hole(Mode::CloseAtOnce);
    good2.SetPathBehavior("gstatic", {Mode::ServerError, 0, 0, false}); // good2 passes the http check only
    origin.Set("/r-a.txt", "text/plain",
               "# list a\r\n" + N(good1.Address()) + "\r\nhttp://" + N(good2.Address()) + "\r\n" + N(html.Address()) +
                   "\r\n10.0.0.1:8080\r\n192.168.1.5:3128\r\nsocks5://8.8.8.8:1080\r\n" + N(good1.Address()) + "\r\nnot a proxy\r\n");
    origin.Set("/r-b.json", "application/json",
               "[{\"proxy\":\"http://" + N(good3.Address()) + "\",\"protocol\":\"http\",\"ip\":\"127.0.0.1\",\"port\":" + std::to_string(good3.port()) +
                   ",\"https\":true,\"geolocation\":{\"country\":\"FR\"}},{\"proxy\":\"http://" + N(wrong.Address()) + "\",\"geolocation\":{\"country\":\"DE\"}}]");
    origin.Set("/r-c.txt", "text/plain", N(closed.Address()) + ":Germany\n" + N(good1.Address()) + ":Germany\n" + N(gone.Address()) + ":France\n");
    origin.Set("/r-d.txt", "text/plain", "overloaded", 500);
    // a list server that hangs up (a refused connection would cost two seconds on Windows)
    proxy::SetSourcesForTests(std::vector<proxy::Source>{
        MakeSource("list-a", origin.DirectUrl("/r-a.txt")), MakeSource("list-b", origin.DirectUrl("/r-b.json")), MakeSource("list-c", origin.DirectUrl("/r-c.txt")),
        MakeSource("list-d", origin.DirectUrl("/r-d.txt")), MakeSource("list-e", L"http://" + hole.Address() + L"/r-e.txt")});

    size_t lastTested = 0;
    bool orderly = true, sawSaved = false;
    proxy::RefreshOptions options = QuickRefresh();
    options.progress = [&](const proxy::RefreshProgress& p) {
        orderly = orderly && p.tested >= lastTested && p.working <= p.tested && p.tested <= std::max<size_t>(p.candidates, 1);
        sawSaved = sawSaved || p.source == L"saved";
        lastTested = p.tested;
        return true;
    };

    const ULONGLONG started = UnixNow();
    proxy::RefreshResult r;
    Check(proxy::Refresh(options, r) == S_OK && !r.cancelled && !r.timedOut && !r.listsFromCache, "refresh: a refresh from five lists completes");
    Note("first refresh: " + Describe(r));
    Check(r.sources.size() == 5, "refresh: one report per source");
    if (r.sources.size() == 5) {
        const proxy::SourceReport& a = r.sources[0];
        Check(a.name == L"list-a" && a.candidates == 3 && a.nonHttp == 1 && SUCCEEDED(a.error) && a.status == 200 && !a.cached,
              "refresh: list a: three HTTP proxies, the SOCKS one left out, the private and junk lines dropped");
        Check(r.sources[1].name == L"list-b" && r.sources[1].candidates == 2 && SUCCEEDED(r.sources[1].error), "refresh: list b: the JSON list is read");
        Check(r.sources[2].name == L"list-c" && r.sources[2].candidates == 3 && SUCCEEDED(r.sources[2].error), "refresh: list c: ip:port:Country lines are read");
        Check(FAILED(r.sources[3].error) && r.sources[3].status == 500 && r.sources[3].candidates == 0, "refresh: list d: an error status is reported, nothing is taken from it");
        Check(FAILED(r.sources[4].error) && r.sources[4].status == 0, "refresh: list e: an unreachable list is reported");
    }
    Check(r.candidates == 7 && r.tested == 7 && r.working == 3 && r.https == 2 && r.kept == 0, "refresh: seven distinct candidates are tested, three work (two of them with https)");
    Check(orderly && !sawSaved, "refresh: the progress is monotonic and does not know \"saved\" proxies on a first run");

    const std::map<std::wstring, proxy::Proxy> pool = ByAddress(proxy::Working());
    Check(pool.size() == 3 && pool.count(good1.Address()) && pool.count(good2.Address()) && pool.count(good3.Address()), "refresh: exactly the three good proxies are kept");
    if (pool.size() == 3 && pool.count(good1.Address()) && pool.count(good2.Address()) && pool.count(good3.Address())) {
        const proxy::Proxy& p1 = pool.at(good1.Address());
        const proxy::Proxy& p2 = pool.at(good2.Address());
        const proxy::Proxy& p3 = pool.at(good3.Address());
        Check(p1.country == L"DE" && p1.https, "refresh: a later list gives the country that the first one lacked; https is detected");
        Check(p2.country.empty() && !p2.https, "refresh: a proxy that fails the second check stays usable for plain http");
        Check(p3.country == L"FR" && p3.https, "refresh: the country of a JSON record");
        Check(p1.failures == 0 && p2.failures == 0 && p3.failures == 0 && p1.latencyMs < 3000 && p2.latencyMs < 3000 && p3.latencyMs < 3000, "refresh: no failure, a latency");
        Check(p1.checkedAt + 1 >= started && p1.checkedAt <= UnixNow() + 1, "refresh: the check time is recorded");
    }
    const std::vector<proxy::Proxy> ranked = proxy::Working();
    Check(ranked.size() == 3 && ranked.back().address == good2.Address(), "refresh: the proxy without https ranks last");
    Check(proxy::Working(L"FR").front().address == good3.Address() && proxy::Working(L"de").front().address == good1.Address(), "refresh: the country ranks first, whatever the case");
    Check(OnlyChecks(good1) && OnlyChecks(good2) && OnlyChecks(good3) && OnlyChecks(html) && OnlyChecks(wrong) && OnlyChecks(closed) && OnlyChecks(gone),
          "refresh: the proxies received nothing but the check requests (the lists never travel through them)");
    Check(good1.Requests() >= 1 && html.Requests() >= 1 && wrong.Requests() >= 1 && closed.Requests() >= 1 && gone.Requests() >= 1, "refresh: every candidate was tested");
    Check(origin.Hits("/r-a.txt") == 1 && origin.Hits("/r-b.json") == 1 && origin.Hits("/r-c.txt") == 1, "refresh: every list is read once, directly");
    Check(proxy::LastRefresh() + 1 >= started && proxy::LastRefresh() <= UnixNow() + 1, "refresh: the time of the refresh is recorded");

    const fs::path directory = proxy::StorageDirectory();
    const std::string saved = ReadText(directory / L"proxies.txt");
    Check(saved.rfind("maximus-proxies 1\nrefresh ", 0) == 0 && Lines(saved) == 5 && !Has(saved, N(html.Address())) && !Has(saved, "\r"), "persist: proxies.txt holds the header and the three proxies");
    Check(Exists(directory / L"candidates.txt") && !Exists(directory / L"proxies.txt.tmp") && !Exists(directory / L"candidates.txt.tmp"), "persist: the files are written atomically (no temporary file is left)");

    // the lists read less than five minutes ago are not read again
    proxy::RefreshResult cached;
    Check(proxy::Refresh(options, cached) == S_OK && cached.listsFromCache && origin.Hits("/r-a.txt") == 1 && origin.Hits("/r-d.txt") == 1, "cache: the lists are not read again within five minutes");
    Check(cached.sources.size() == 5 && std::all_of(cached.sources.begin(), cached.sources.end(), [](const proxy::SourceReport& s) { return s.cached; }), "cache: the reports say so");
    Check(cached.kept == 3 && cached.working == 3 && cached.tested == 7 && cached.candidates == 7,
          "cache: the three proxies of the pool are tested again with the four others (" + Describe(cached) + ")");
    Note("cached refresh: " + Describe(cached));
    Check(orderly, "cache: the progress stays monotonic");

    // the cache survives a restart: the pool is reloaded from the files
    const std::map<std::wstring, proxy::Proxy> before = ByAddress(proxy::Working());
    proxy::SetStorageDirectory(directory);
    const std::map<std::wstring, proxy::Proxy> after = ByAddress(proxy::Working());
    bool same = before.size() == after.size() && before.size() == 3;
    for (const auto& [address, entry] : before) same = same && after.count(address) && SameProxy(entry, after.at(address));
    Check(same, "persist: the pool is read back unchanged from the file");
    proxy::RefreshResult disk;
    Check(proxy::Refresh(options, disk) == S_OK && disk.listsFromCache && origin.Hits("/r-a.txt") == 1 && disk.candidates == 7, "cache: the candidates are read from the disk after a restart");
    Check(disk.sources.size() == 1 && disk.sources[0].cached && disk.sources[0].candidates == 7, "cache: one report for the saved lists");

    // force reads them again; a country not served by the cache does too
    options.force = true;
    proxy::RefreshResult forced;
    Check(proxy::Refresh(options, forced) == S_OK && !forced.listsFromCache && origin.Hits("/r-a.txt") == 2 && forced.sources.size() == 5, "cache: force reads the lists again");
    options.force = false;
    options.country = L"FR";
    proxy::RefreshResult french;
    Check(proxy::Refresh(options, french) == S_OK && !french.listsFromCache && origin.Hits("/r-a.txt") == 3, "cache: lists read without a country are not reused for a country");
    Check(proxy::Refresh(options, french) == S_OK && french.listsFromCache && origin.Hits("/r-a.txt") == 3, "cache: but they are for the same country");
    options.country = L"de";
    Check(proxy::Refresh(options, french) == S_OK && !french.listsFromCache && origin.Hits("/r-a.txt") == 4, "cache: another country reads them again");

    // the preferred country is tested first, whatever the random order: only its two candidates (one of them hangs up) are tested
    options.country = L"FR";
    options.maxTests = 1;
    options.concurrency = 1;
    const auto foreignRequests = [&] { return good1.Requests() + good2.Requests() + html.Requests() + wrong.Requests() + closed.Requests(); };
    const size_t foreign = foreignRequests();
    bool always = true;
    std::string seen;
    for (int i = 0; i < 4; ++i) {
        proxy::Clear();
        proxy::RefreshResult one;
        const HRESULT hr = proxy::Refresh(options, one);
        const std::vector<proxy::Proxy> found = proxy::Working();
        always = always && hr == S_OK && one.tested == 1 && (found.empty() ? one.working == 0 : found.size() == 1 && found[0].address == good3.Address());
        seen += " [" + Describe(one) + "]";
    }
    Check(always && foreignRequests() == foreign, "country: with one test only, a proxy of the preferred country is the one tested:" + seen);
    proxy::Clear();
    Check(proxy::Count() == 0 && proxy::LastRefresh() == 0 && !Exists(directory / L"proxies.txt") && !Exists(directory / L"candidates.txt"), "persist: Clear forgets the pool, the lists and their files");
}

void TestRefreshHostile(Origin& origin) {
    Phase("pool: hostile lists");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    FakeProxy good;
    // a country that tries to inject fields and lines into the files of the pool
    origin.Set("/h-a.json", "application/json",
               "{\"data\":[{\"ip\":\"127.0.0.1\",\"port\":\"" + std::to_string(good.port()) +
                   "\",\"protocols\":[\"http\"],\"country\":\"FR\\t20.9.9.9:8080\\t1\\t1\\t9999999999\\t0\\n20.9.9.8:8080\\t\\t1\\t1\\t9999999999\\t0\"}]}");
    proxy::SetSourcesForTests(std::vector<proxy::Source>{MakeSource("hostile", origin.DirectUrl("/h-a.json"))});
    proxy::RefreshResult r;
    Check(proxy::Refresh(QuickRefresh(), r) == S_OK && r.working == 1, "hostile: a record with an odd country still gives its proxy");
    const std::vector<proxy::Proxy> found = proxy::Working();
    Check(found.size() == 1 && found[0].country.empty(), "hostile: a country with control characters is dropped, not kept");
    const fs::path directory = proxy::StorageDirectory();
    const std::string proxies = ReadText(directory / L"proxies.txt"), lists = ReadText(directory / L"candidates.txt");
    Check(Lines(proxies) == 3 && !Has(proxies, "20.9.9."), "hostile: nothing was injected into proxies.txt");
    Check(Lines(lists) == 4 && !Has(lists, "20.9.9."), "hostile: nothing was injected into candidates.txt");
    proxy::SetStorageDirectory(directory);
    Check(proxy::Count() == 1 && proxy::Working()[0].address == good.Address(), "hostile: reloading the files gives the same single proxy");
}

void TestRefreshLimits(Origin& origin) {
    Phase("pool: refresh limits");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    std::vector<std::unique_ptr<FakeProxy>> fakes;
    std::string text;
    for (int i = 0; i < 24; ++i) {
        fakes.push_back(std::make_unique<FakeProxy>());
        fakes.back()->SetBehavior({Mode::Good, 100, 0, false});
        text += N(fakes.back()->Address()) + "\n";
    }
    origin.Set("/l-list.txt", "text/plain", text);
    proxy::SetSourcesForTests(std::vector<proxy::Source>{MakeSource("many", origin.DirectUrl("/l-list.txt"))});
    const auto requests = [&] {
        size_t total = 0;
        for (const auto& f : fakes) total += f->Requests();
        return total;
    };

    // enough proxies: stop
    proxy::RefreshOptions options = QuickRefresh();
    options.maxWorking = 3;
    options.concurrency = 2;
    proxy::RefreshResult r;
    ULONGLONG start = Now();
    Check(proxy::Refresh(options, r) == S_OK && !r.cancelled && !r.timedOut, "limits: a refresh that finds enough proxies completes normally");
    Check(r.working >= 3 && r.working <= 4 && r.tested == r.working && r.candidates == 24, "limits: it stops as soon as maxWorking proxies work (at most one more per extra thread)");
    Check(proxy::Count() == r.working && requests() <= 16 && Now() - start < 4000, "limits: the tests still running were cancelled, the others never started");

    // at most maxTests
    proxy::Clear();
    options = QuickRefresh();
    options.maxTests = 5;
    options.maxWorking = 100;
    options.concurrency = 5;
    Check(proxy::Refresh(options, r) == S_OK && r.tested == 5 && r.working == 5 && r.candidates == 24, "limits: maxTests bounds the number of tests");
    Check(proxy::Count() == 5, "limits: only the tested proxies are kept");

    // the connection budget: 16 at most, whatever is asked
    proxy::Clear();
    options = QuickRefresh();
    options.maxWorking = 100;
    options.concurrency = 100;
    proxy::PeakConnections(true);
    Check(proxy::Refresh(options, r) == S_OK && r.tested == 24 && r.working == 24, "limits: all 24 proxies are tested");
    const size_t wide = proxy::PeakConnections();
    Check(wide <= proxy::kMaxConnections && wide >= 6, "limits: concurrency 100 is clamped to the budget of 16 connections (peak " + std::to_string(wide) + ")");
    proxy::Clear();
    options.concurrency = 3;
    proxy::PeakConnections(true);
    Check(proxy::Refresh(options, r) == S_OK && r.tested == 24, "limits: a narrower refresh also completes");
    const size_t narrow = proxy::PeakConnections();
    Check(narrow <= 3 && narrow >= 2, "limits: concurrency 3 holds at most 3 connections (peak " + std::to_string(narrow) + ")");
    Check(proxy::ActiveConnections() == 0, "limits: every permit is back");
}

void TestRefreshStop(Origin& origin) {
    Phase("pool: refresh stop");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    std::vector<std::unique_ptr<FakeProxy>> stalls;
    std::string text;
    for (int i = 0; i < 16; ++i) {
        stalls.push_back(std::make_unique<FakeProxy>(Mode::Stall));
        text += N(stalls.back()->Address()) + "\n";
    }
    origin.Set("/s-list.txt", "text/plain", text);
    proxy::SetSourcesForTests(std::vector<proxy::Source>{MakeSource("stalled", origin.DirectUrl("/s-list.txt"))});
    const auto contacted = [&] {
        size_t total = 0;
        for (const auto& f : stalls) total += f->Requests();
        return total;
    };
    proxy::RefreshOptions options = QuickRefresh();
    options.test.connectTimeoutMs = 30000;
    options.test.totalTimeoutMs = 30000;

    // cancellation from the progress callback, with sixteen tests stuck in sixteen stalled proxies
    {
        std::atomic<ULONGLONG> cancelledAt{0};
        const ULONGLONG began = Now();
        options.progress = [&](const proxy::RefreshProgress&) {
            if (Now() - began < 800) return true;
            if (!cancelledAt) cancelledAt = Now();
            return false;
        };
        proxy::RefreshResult r;
        const HRESULT hr = proxy::Refresh(options, r);
        const ULONGLONG ended = Now();
        Check(hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) && r.cancelled && !r.timedOut, "stop: the progress callback cancels the refresh");
        Check(cancelledAt != 0 && ended - cancelledAt < 2000, "stop: the cancellation took effect within 2 s (" + std::to_string(ended - cancelledAt) + " ms)");
        Check(contacted() >= 12, "stop: the sixteen tests were really running (" + std::to_string(contacted()) + " requests)");
        Check(r.tested == 0 && r.working == 0 && proxy::Count() == 0 && proxy::ActiveConnections() == 0, "stop: nothing is kept, every thread and permit is back");
    }

    // the overall limit
    {
        options.progress = nullptr;
        options.maxMs = 1200;
        proxy::RefreshResult r;
        const HRESULT hr = proxy::Refresh(options, r);
        Check(hr == S_OK && r.timedOut && !r.cancelled && r.milliseconds >= 1000 && r.milliseconds < 3500, "stop: maxMs ends the refresh (" + std::to_string(r.milliseconds) + " ms)");
        Check(r.tested == 0 && proxy::ActiveConnections() == 0, "stop: the tests cut by the limit are not counted");
    }

    // one refresh at a time
    {
        std::atomic<bool> release{false};
        proxy::RefreshOptions first = options;
        first.maxMs = 0;
        first.progress = [&](const proxy::RefreshProgress&) { return !release.load(); };
        proxy::RefreshResult running;
        std::thread worker([&] { proxy::Refresh(first, running); });
        Sleep(500);
        proxy::RefreshResult second;
        const ULONGLONG start = Now();
        Check(proxy::Refresh(QuickRefresh(), second) == HRESULT_FROM_WIN32(ERROR_BUSY) && Now() - start < 1000, "stop: a second refresh at the same time is refused at once");
        release = true;
        worker.join();
        Check(running.cancelled && proxy::ActiveConnections() == 0, "stop: the first one ends when cancelled");
    }
}

void TestRefreshEmpty(Origin& origin) {
    Phase("pool: refresh without candidates");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    origin.Set("/e-empty.txt", "text/plain", "");
    origin.Set("/e-fail.txt", "text/plain", "busy", 503);
    origin.Set("/e-junk.txt", "text/plain", "<html>no proxies here</html>\n10.0.0.1:3128\nlocalhost:8080\n");
    proxy::RefreshResult r;
    proxy::SetSourcesForTests(std::vector<proxy::Source>{MakeSource("empty", origin.DirectUrl("/e-empty.txt")), MakeSource("junk", origin.DirectUrl("/e-junk.txt"))});
    Check(proxy::Refresh(QuickRefresh(), r) == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && r.candidates == 0 && r.tested == 0 && r.sources.size() == 2 && r.sources[0].status == 200,
          "empty: lists that answer without any usable address give ERROR_NOT_FOUND");
    FakeProxy hole(Mode::CloseAtOnce); // hangs up on every request
    proxy::SetSourcesForTests(std::vector<proxy::Source>{MakeSource("down", origin.DirectUrl("/e-fail.txt")), MakeSource("gone", L"http://" + hole.Address() + L"/x")});
    Check(proxy::Refresh(QuickRefresh(), r) == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && r.sources.size() == 2 && FAILED(r.sources[0].error) && FAILED(r.sources[1].error),
          "empty: sources that all fail give ERROR_NOT_FOUND, with their errors");
    const size_t hits = origin.Hits("/e-fail.txt");
    Check(proxy::Refresh(QuickRefresh(), r) == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && origin.Hits("/e-fail.txt") == hits + 1 && !r.listsFromCache, "empty: a failed reading is not cached");
}

void TestRefreshKept(Origin& origin) {
    Phase("pool: kept proxies");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    FakeProxy slow, gone(Mode::CloseAtOnce);
    slow.SetBehavior({Mode::Good, 300, 0, false});
    const std::wstring dead = gone.Address();
    SetPool({dead, slow.Address()}); // the dead one is the best of the pool
    origin.Set("/k-list.txt", "text/plain", "");
    proxy::SetSourcesForTests(std::vector<proxy::Source>{MakeSource("none", origin.DirectUrl("/k-list.txt"))});
    proxy::RefreshOptions options = QuickRefresh();
    options.concurrency = 1;
    bool sawSaved = false;
    options.progress = [&](const proxy::RefreshProgress& p) {
        sawSaved = sawSaved || (p.source == L"saved" && p.tested <= 1);
        return true;
    };
    proxy::RefreshResult r;
    Check(proxy::Refresh(options, r) == S_OK && r.candidates == 2 && r.tested == 2 && r.working == 1 && r.kept == 1, "kept: the proxies of the pool are tested again, one passes");
    Check(sawSaved, "kept: they are the first ones tested (source \"saved\")");
    std::map<std::wstring, proxy::Proxy> pool = ByAddress(proxy::Working());
    Check(pool.size() == 2 && pool[dead].failures == 1 && pool[slow.Address()].failures == 0, "kept: the one that failed counts one failure, the other none");
    slow.SetBehavior({Mode::Good, 0, 0, false});
    options.progress = nullptr;
    Check(proxy::Refresh(options, r) == S_OK && proxy::Count() == 2 && ByAddress(proxy::Working())[dead].failures == 2, "kept: a second failure");
    Check(proxy::Refresh(options, r) == S_OK && proxy::Count() == 1 && proxy::Working()[0].address == slow.Address(), "kept: three consecutive failures remove the proxy");
    Check(proxy::Refresh(options, r) == S_OK && r.candidates == 1 && r.tested == 1 && r.kept == 1, "kept: only the remaining proxy is tested afterwards (" + Describe(r) + ")");

    // a proxy that fails once and then works again starts from zero
    proxy::Report(slow.Address(), false);
    Check(proxy::Working()[0].failures == 1, "kept: a failure reported by the relay counts");
    Check(proxy::Refresh(options, r) == S_OK && proxy::Working()[0].failures == 0, "kept: passing a new test resets the failures");
}

// ---- What a refresh sends, seen by a transport that answers without any network -----------------------------------------
constexpr HRESULT kCannotConnect = HRESULT_FROM_WIN32(12029); // ERROR_WINHTTP_CANNOT_CONNECT

struct Wire {
    std::mutex mutex;
    std::set<std::wstring> good;               // proxies that pass both checks
    std::map<std::wstring, std::string> lists; // URL of a list -> its text
    std::vector<std::wstring> tested;          // proxy of each http check, in order of arrival
    std::vector<std::wstring> reads;           // URL of each request made without a proxy
    std::string violation;                     // the first rule that a request broke
    std::atomic<int> inFlight{0};
    std::atomic<int> peak{0};
    DWORD delayMs = 20;

    void Reset() {
        std::lock_guard lock(mutex);
        good.clear();
        lists.clear();
        tested.clear();
        reads.clear();
        violation.clear();
        inFlight = 0;
        peak = 0;
        delayMs = 20;
    }
};
Wire g_wire;

HRESULT WireTransport(const net::HttpRequest& request, net::HttpResult& result) {
    result = {};
    Wire& wire = g_wire;
    std::unique_lock lock(wire.mutex);
    if (request.proxy.empty()) {
        wire.reads.push_back(request.url);
        if ((request.direct || request.method != L"GET" || !request.body.empty() || !request.headers.empty()) && wire.violation.empty())
            wire.violation = "a list was not read with a plain GET";
        const auto list = wire.lists.find(request.url);
        result.status = list == wire.lists.end() ? 404 : 200;
        if (list != wire.lists.end()) result.body = list->second;
        return S_OK;
    }
    const std::string url = N(request.url);
    const bool plain = url == "http://www.msftconnecttest.com/connecttest.txt";
    const bool tunnel = url == "https://www.gstatic.com/generate_204" || url == "http://www.gstatic.com/generate_204";
    if (!plain && !tunnel && wire.violation.empty()) wire.violation = "a request through a proxy to " + url;
    if ((request.method != L"GET" || !request.body.empty() || request.direct || request.headers != L"Cache-Control: no-cache\r\n" ||
         request.mediaRead != net::HttpRequest::MediaRead::None || request.timeoutMs == 0 || request.cancel == nullptr) &&
        wire.violation.empty())
        wire.violation = "a check that is not a plain GET with a time-out and a way to cancel it";
    if (plain) wire.tested.push_back(request.proxy);
    const bool works = wire.good.count(request.proxy) != 0;
    const DWORD delay = wire.delayMs;
    lock.unlock();

    const int now = ++wire.inFlight;
    int seen = wire.peak;
    while (now > seen && !wire.peak.compare_exchange_weak(seen, now)) {
    }
    Sleep(delay);
    --wire.inFlight;
    if (!works) return kCannotConnect;
    if (plain) {
        result.status = 200;
        result.body = "Microsoft Connect Test";
    } else {
        result.status = 204;
    }
    return S_OK;
}

std::wstring FakeAddress(uint32_t i) { return W(Quad(PublicIp(i))) + L":" + std::to_wstring(20000 + i % 5000); }

std::vector<std::string> FileNames(const fs::path& directory) {
    std::vector<std::string> names;
    std::error_code ignored;
    for (fs::directory_iterator it(directory, ignored), end; !ignored && it != end; it.increment(ignored)) names.push_back(it->path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

void TestRefreshWire() {
    Phase("pool: what a refresh sends");
    ResetState();
    g_wire.Reset();
    net::SetTransport(WireTransport);
    const std::wstring listUrls[3] = {L"http://lists.test/a.txt", L"http://lists.test/b.txt", L"http://lists.test/c.txt"};
    std::string text[3];
    std::vector<std::wstring> all, start;
    for (uint32_t i = 0; i < 600; ++i) {
        const std::wstring address = FakeAddress(i);
        all.push_back(address);
        text[i % 3] += N(address) + "\n";
        if (i % 3 == 0 && start.size() < 12) start.push_back(address);
        if (i % 7 == 0) g_wire.good.insert(address);
    }
    std::vector<proxy::Source> sources;
    for (int i = 0; i < 3; ++i) {
        g_wire.lists[listUrls[i]] = text[i];
        sources.push_back(MakeSource(std::string("wire-") + static_cast<char>('a' + i), listUrls[i]));
    }
    proxy::SetSourcesForTests(sources);

    // the defaults of a refresh: 300 tests, 16 at a time, stop at 30 working proxies
    const proxy::RefreshOptions options{};
    proxy::RefreshResult r;
    ULONGLONG began = Now();
    const HRESULT hr = proxy::Refresh(options, r);
    Check(hr == S_OK && !r.cancelled && !r.timedOut && !r.listsFromCache && Now() - began < 20000, "wire: a refresh with the defaults completes");
    Check(r.candidates == 600 && r.sources.size() == 3 && r.sources[0].candidates == 200 && r.sources[1].candidates == 200 && r.sources[2].candidates == 200,
          "wire: 600 distinct candidates come from the three lists");
    Check(r.tested <= 300 && r.working >= 30 && r.working <= 45 && r.https == r.working && proxy::Count() == r.working,
          "wire: it stops at 30 working proxies (a test already running may still add one: " + std::to_string(r.working) + ")");
    bool onlyGood = true;
    for (const proxy::Proxy& p : proxy::Working()) onlyGood = onlyGood && g_wire.good.count(p.address) && p.https && p.failures == 0;
    Check(onlyGood, "wire: only the proxies that passed are kept");
    Check(g_wire.violation.empty(), "wire: every request through a proxy is one of the two checks: " + g_wire.violation);
    Check(g_wire.peak >= 6 && g_wire.peak <= 16, "wire: at most 16 tests at a time (peak " + std::to_string(g_wire.peak.load()) + ")");
    std::set<std::wstring> distinct(g_wire.tested.begin(), g_wire.tested.end());
    bool known = true;
    for (const std::wstring& a : distinct) known = known && std::find(all.begin(), all.end(), a) != all.end();
    Check(distinct.size() == g_wire.tested.size() && g_wire.tested.size() >= r.tested && g_wire.tested.size() <= r.tested + 16 && known, "wire: no candidate is tested twice");
    Check(g_wire.reads.size() == 3 && std::set<std::wstring>(g_wire.reads.begin(), g_wire.reads.end()) == std::set<std::wstring>(std::begin(listUrls), std::end(listUrls)),
          "wire: each list is read once, without a proxy");

    // nothing but the two files, and no address of a list or a check in them
    const fs::path directory = proxy::StorageDirectory();
    Check(FileNames(directory) == std::vector<std::string>{"candidates.txt", "proxies.txt"}, "wire: the pool writes two files and nothing else");
    bool clean = true;
    for (const char* name : {"candidates.txt", "proxies.txt"}) {
        const std::string content = ReadText(directory / name);
        clean = clean && !Has(content, "://") && !Has(content, "lists.test") && !Has(content, "msftconnecttest") && !Has(content, "gstatic") && !Has(content, "http");
    }
    Check(clean, "wire: no URL is written to the disk");

    // five minutes: no new reading
    const size_t reads = g_wire.reads.size();
    proxy::RefreshResult again;
    Check(proxy::Refresh(options, again) == S_OK && again.listsFromCache && g_wire.reads.size() == reads && again.working >= 30 && again.kept >= 20,
          "wire: the second refresh does not read the lists again, the proxies of the pool come first");

    // at most 300 tests
    g_wire.good.clear();
    proxy::Clear();
    g_wire.tested.clear();
    g_wire.reads.clear();
    g_wire.peak = 0;
    proxy::RefreshResult none;
    began = Now();
    Check(proxy::Refresh(options, none) == S_OK && none.tested == 300 && none.working == 0 && none.candidates == 600 && !none.listsFromCache && Now() - began < 20000,
          "wire: 300 tests at most when nothing works");
    Check(g_wire.tested.size() == 300 && std::set<std::wstring>(g_wire.tested.begin(), g_wire.tested.end()).size() == 300 && g_wire.reads.size() == 3 && g_wire.peak <= 16 &&
              g_wire.violation.empty() && proxy::Count() == 0,
          "wire: 300 different proxies were tested");

    // random order
    proxy::RefreshOptions few = options;
    few.maxTests = 12;
    few.concurrency = 1;
    std::vector<std::wstring> order[2];
    for (int round = 0; round < 2; ++round) {
        g_wire.tested.clear();
        proxy::RefreshResult shuffled;
        Check(proxy::Refresh(few, shuffled) == S_OK && shuffled.tested == 12, "wire: twelve tests");
        order[round] = g_wire.tested;
    }
    Check(order[0].size() == 12 && order[1].size() == 12 && order[0] != start && order[1] != start && order[0] != order[1], "wire: the candidates are tested in a random order");
    net::SetTransport(nullptr);
}

// ---- The files ---------------------------------------------------------------------------------------------------
std::string StoredLine(const std::string& address, const std::string& country, const std::string& https, const std::string& latency, ULONGLONG checked, const std::string& failures) {
    return address + "\t" + country + "\t" + https + "\t" + latency + "\t" + std::to_string(checked) + "\t" + failures + "\n";
}

void TestPoolFiles() {
    Phase("pool: files");
    ResetState();
    const fs::path root = proxy::StorageDirectory();
    const ULONGLONG now = UnixNow();
    std::error_code ignored;
    int serial = 0;
    const auto load = [&](const std::string& bytes) {
        const fs::path directory = root / (L"case-" + std::to_wstring(++serial));
        fs::remove_all(directory, ignored);
        WriteText(directory / L"proxies.txt", bytes);
        proxy::SetStorageDirectory(directory);
        return directory;
    };
    const std::string header = "maximus-proxies 1\nrefresh " + std::to_string(now - 100) + "\n";

    // old entries and entries with three failures do not come back
    {
        std::string file = header;
        file += StoredLine("20.1.1.1:8080", "FR", "1", "120", now - 100, "0");
        file += StoredLine("20.1.1.2:8080", "FR", "0", "120", now - 8 * 86400, "0");
        file += StoredLine("20.1.1.3:8080", "", "0", "500", now - 6 * 86400, "2");
        file += StoredLine("20.1.1.4:8080", "", "0", "50", now - 10, "3");
        file += StoredLine("20.1.1.5:8080", "DE", "1", "70", now + 864000, "0");
        load(file);
        const std::map<std::wstring, proxy::Proxy> pool = ByAddress(proxy::Working());
        Check(pool.size() == 3 && pool.count(L"20.1.1.1:8080") && pool.count(L"20.1.1.3:8080") && pool.count(L"20.1.1.5:8080"),
              "files: entries older than 7 days or with 3 failures are dropped when the file is read");
        if (pool.size() == 3 && pool.count(L"20.1.1.1:8080") && pool.count(L"20.1.1.3:8080") && pool.count(L"20.1.1.5:8080")) {
            const proxy::Proxy& fresh = pool.at(L"20.1.1.1:8080");
            Check(fresh.country == L"FR" && fresh.https && fresh.latencyMs == 120 && fresh.checkedAt == now - 100 && fresh.failures == 0, "files: an entry is read as written");
            Check(pool.at(L"20.1.1.3:8080").failures == 2, "files: two failures are remembered");
            Check(pool.at(L"20.1.1.5:8080").checkedAt <= UnixNow() + 1, "files: a check time in the future is clamped");
        }
        Check(proxy::LastRefresh() == now - 100, "files: the time of the last refresh is read");
    }

    // a hostile file: every bad line is skipped, the good ones stay
    {
        const auto row = [&](const std::string& address, const std::string& country, const std::string& https, const std::string& latency, const std::string& failures = "0") {
            return StoredLine(address, country, https, latency, now - 5, failures);
        };
        std::string file = "maximus-proxies 1\nrefresh 99999999999999999999999999\n";
        file += row("20.2.2.1:8080", "FR", "1", "100");
        file += row("10.0.0.1:8080", "", "0", "100");
        file += row("127.0.0.1:8080", "", "0", "100");
        file += row("example.org:8080", "", "0", "100");
        file += row("20.2.2.2:25", "", "0", "100");
        file += row("20.2.2.3:8080", "", "2", "100");
        file += row("20.2.2.4:8080", "", "0", "-5");
        file += "20.2.2.5:8080\t\t0\t100\t" + std::to_string(now - 5) + "\t0\textra\n";
        file += row("20.2.2.6:8080", std::string("F\x1c") + "R", "0", "100");
        file += row("20.2.2.7:8080", "", "0", "100");
        file += row("20.2.2.7:8080", "DE", "0", "100");
        file += std::string(400, 'x') + "\n";
        file += row("20.2.2.8:8080", "", "0", "99999999999999999999");
        file += row("20.2.2.9:8080", "", "1", "999999999");
        file += row("01.2.2.10:8080", "", "0", "100");
        file += row("20.2.2.11:8080", "", "0", "100", "7");
        file += "20.2.2.12:8080\r\n\n\t\t\t\t\t\n";
        load(file);
        const std::map<std::wstring, proxy::Proxy> pool = ByAddress(proxy::Working());
        std::set<std::wstring> names;
        for (const auto& [address, entry] : pool) names.insert(address);
        Check(names == std::set<std::wstring>{L"20.2.2.1:8080", L"20.2.2.6:8080", L"20.2.2.7:8080", L"20.2.2.9:8080"},
              "files: private and loopback addresses, names, service ports, bad numbers and flags, extra fields and long lines are skipped");
        if (names.count(L"20.2.2.6:8080") && names.count(L"20.2.2.7:8080") && names.count(L"20.2.2.9:8080")) {
            Check(pool.at(L"20.2.2.6:8080").country.empty(), "files: a country with a control character is not read");
            Check(pool.at(L"20.2.2.7:8080").country.empty(), "files: the first of two entries of the same proxy wins");
            Check(pool.at(L"20.2.2.9:8080").latencyMs == 600000, "files: an absurd latency is clamped");
        }
        Check(proxy::LastRefresh() == 0, "files: a time that does not fit is ignored");
    }

    // damaged files
    {
        Rng rng(0xBADF11E);
        std::string random(4096, '\0');
        for (char& c : random) c = static_cast<char>(rng.Below(256));
        const std::string valid = StoredLine("20.3.3.1:8080", "FR", "0", "10", now, "0");
        std::string withNul = header + valid;
        for (size_t i = 0; i < withNul.size(); i += 7) withNul[i] = '\0';
        std::string big = header;
        for (uint32_t i = 0; big.size() < (2u << 20) + 4096; ++i) big += StoredLine(N(FakeAddress(i)), "FR", "0", "10", now, "0");
        std::string thousands = header;
        for (uint32_t i = 0; i < 5000; ++i) thousands += StoredLine(N(FakeAddress(i)), "", "0", std::to_string(100 + i), now, "0");
        std::string crlf = ReplaceAll(header + valid, "\n", "\r\n");
        struct Case {
            const char* name;
            std::string bytes;
            size_t expected;
        };
        const Case cases[] = {
            {"empty", "", 0},
            {"header only", "maximus-proxies 1\n", 0},
            {"random bytes", random, 0},
            {"header then random bytes", header + random, 0},
            {"wrong version", "maximus-proxies 2\n" + valid, 0},
            {"no header", valid, 0},
            {"NUL bytes", withNul, 0},
            {"more than 2 MB", big, 0},
            {"CRLF line ends", crlf, 1},
            {"5000 entries: 1000 are read, the best 300 kept", thousands, 300},
        };
        for (const Case& c : cases) {
            load(c.bytes);
            Check(proxy::Count() == c.expected, std::string("files: ") + c.name + " (" + std::to_string(proxy::Count()) + " entries)");
        }
        load(thousands);
        DWORD slowest = 0;
        for (const proxy::Proxy& p : proxy::Working()) slowest = std::max(slowest, p.latencyMs);
        Check(proxy::Count() == 300 && slowest == 399, "files: the entries kept are the 300 best (the slowest has " + std::to_string(slowest) + " ms)");
    }

    // a pool survives a restart; another directory is another pool
    {
        const fs::path a = root / L"dir-a", b = root / L"dir-b";
        proxy::SetStorageDirectory(a);
        Check(proxy::Count() == 0 && proxy::LastRefresh() == 0, "files: an empty directory gives an empty pool");
        const proxy::Proxy first = Entry(L"20.4.4.1:8080", L"FR", true, 120, 0, now - 50);
        const proxy::Proxy second = Entry(L"20.4.4.2:3128", L"", false, 900, 1, now - 3600);
        proxy::AddForTests({first, second});
        Check(Exists(a / L"proxies.txt") && !Exists(a / L"proxies.txt.tmp"), "files: adding proxies writes the file");
        proxy::SetStorageDirectory(a);
        const std::map<std::wstring, proxy::Proxy> pool = ByAddress(proxy::Working());
        Check(pool.size() == 2 && pool.count(first.address) && pool.count(second.address) && SameProxy(pool.at(first.address), first) && SameProxy(pool.at(second.address), second),
              "files: the pool is read back unchanged");
        proxy::SetStorageDirectory(b);
        Check(proxy::Count() == 0 && !Exists(b / L"proxies.txt"), "files: another directory is another pool");
        proxy::AddForTests({Entry(L"20.4.4.3:8080")});
        proxy::SetStorageDirectory(a);
        Check(proxy::Count() == 2, "files: the first pool is unchanged");
        proxy::SetStorageDirectory(b);
        proxy::Clear();
        Check(!Exists(b / L"proxies.txt") && Exists(a / L"proxies.txt") && proxy::Count() == 0, "files: Clear only touches the current directory");
    }

    // a leftover temporary file, and a directory that cannot be written
    {
        const fs::path directory = root / L"stale";
        WriteText(directory / L"proxies.txt.tmp", "half written");
        proxy::SetStorageDirectory(directory);
        proxy::AddForTests({Entry(L"20.6.6.1:8080")});
        Check(!Exists(directory / L"proxies.txt.tmp") && Exists(directory / L"proxies.txt"), "files: a temporary file left behind by a crash is replaced");
        WriteText(root / L"blocker", "a file where a directory is needed");
        proxy::SetStorageDirectory(root / L"blocker" / L"sub");
        proxy::AddForTests({Entry(L"20.7.7.1:8080")});
        Check(proxy::Count() == 1 && proxy::Working()[0].address == L"20.7.7.1:8080", "files: a directory that cannot be written does not stop the pool");
    }

    // expiry in memory
    {
        proxy::SetStorageDirectory(root / L"expiry");
        proxy::AddForTests({Entry(L"20.8.8.1:8080", L"", false, 100, 0, now - 8 * 86400), Entry(L"20.8.8.2:8080", L"", false, 100, 0, now - 6 * 86400)});
        Check(proxy::Count() == 1 && proxy::Working().size() == 1 && proxy::Working()[0].address == L"20.8.8.2:8080", "files: a proxy not checked for more than 7 days is no longer offered");
    }
    proxy::SetStorageDirectory(root);
    for (const fs::path& directory : {root / L"expiry", root / L"stale", root / L"dir-a", root / L"dir-b", root / L"blocker"}) fs::remove_all(directory, ignored);
    for (int i = 1; i <= serial; ++i) fs::remove_all(root / (L"case-" + std::to_wstring(i)), ignored);
}

void TestCandidateFile() {
    Phase("pool: candidate file");
    ResetState();
    g_wire.Reset();
    net::SetTransport(WireTransport);
    const fs::path root = proxy::StorageDirectory();
    const ULONGLONG now = UnixNow();
    std::error_code ignored;
    const std::wstring url = L"http://lists.test/cf.txt";
    std::vector<std::wstring> addresses;
    for (uint32_t i = 0; i < 5; ++i) addresses.push_back(FakeAddress(i));
    g_wire.lists[url] = JoinAddresses(addresses);
    proxy::SetSourcesForTests(std::vector<proxy::Source>{MakeSource("cf", url)});
    proxy::RefreshOptions options = QuickRefresh();
    options.concurrency = 4;

    const auto file = [&](const std::string& fetched, const std::string& country, const std::vector<std::wstring>& list) {
        std::string text = "maximus-proxy-candidates 1\nfetched " + fetched + "\ncountry " + country + "\n";
        for (const std::wstring& a : list) text += N(a) + "\tFR\n";
        return text;
    };
    int serial = 0;
    struct Outcome {
        proxy::RefreshResult result;
        size_t reads = 0;
        fs::path directory;
    };
    const auto run = [&](const std::string& bytes, const std::wstring& country = L"") {
        Outcome out;
        out.directory = root / (L"cf-" + std::to_wstring(++serial));
        fs::remove_all(out.directory, ignored);
        WriteText(out.directory / L"candidates.txt", bytes);
        proxy::SetStorageDirectory(out.directory);
        g_wire.reads.clear();
        proxy::RefreshOptions o = options;
        o.country = country;
        proxy::Refresh(o, out.result);
        out.reads = g_wire.reads.size();
        return out;
    };

    const Outcome fresh = run(file(std::to_string(now - 10), "-", addresses));
    Check(fresh.result.listsFromCache && fresh.reads == 0 && fresh.result.candidates == 5, "candidates: a file read less than five minutes ago replaces the reading");
    const Outcome future = run(file(std::to_string(now + 100000), "-", addresses));
    Check(future.result.listsFromCache && future.reads == 0, "candidates: a date in the future counts as now (not forever)");
    const Outcome stale = run(file(std::to_string(now - 400), "-", addresses));
    Check(!stale.result.listsFromCache && stale.reads == 1 && stale.result.candidates == 5, "candidates: an older file is not used, the list is read again");
    Check(Exists(stale.directory / L"candidates.txt") && !Exists(stale.directory / L"candidates.txt.tmp"), "candidates: the new reading replaces the file");
    const Outcome forCountry = run(file(std::to_string(now - 10), "FR", addresses), L"DE");
    Check(!forCountry.result.listsFromCache && forCountry.reads == 1, "candidates: a file read for another country is not used");
    const Outcome sameCountry = run(file(std::to_string(now - 10), "FR", addresses), L"fr");
    Check(sameCountry.result.listsFromCache && sameCountry.reads == 0, "candidates: a file read for the same country is used");
    const Outcome noCountry = run(file(std::to_string(now - 10), "FR", addresses));
    Check(noCountry.result.listsFromCache && noCountry.reads == 0, "candidates: without a preferred country any file is good");

    Rng rng(0xCAFE);
    std::string random(3000, '\0');
    for (char& c : random) c = static_cast<char>(rng.Below(256));
    const std::string good = file(std::to_string(now - 10), "-", addresses);
    const std::pair<const char*, std::string> damaged[] = {
        {"random bytes", random},
        {"empty file", ""},
        {"wrong header", ReplaceAll(good, "candidates 1", "candidates 9")},
        {"bad date", ReplaceAll(good, "fetched " + std::to_string(now - 10), "fetched yesterday")},
        {"no country line", ReplaceAll(good, "country -\n", "")},
        {"no candidate", file(std::to_string(now - 10), "-", {})},
        {"only private addresses", file(std::to_string(now - 10), "-", {L"10.0.0.1:8080", L"192.168.0.1:3128", L"127.0.0.1:8080"})},
        {"binary after the header", good.substr(0, good.find("country -\n") + 10) + random},
    };
    for (const auto& [name, bytes] : damaged) {
        const Outcome o = run(bytes);
        Check(!o.result.listsFromCache && o.reads == 1 && o.result.candidates == 5, std::string("candidates: ") + name + ": the list is read again");
    }
    const Outcome partly = run(good + "20.9.9.1:80\n20.9.9.2:80\tFR\textra\n" + std::string(300, 'z') + "\n" + N(FakeAddress(77)) + "\tDE\n");
    Check(partly.result.listsFromCache && partly.reads == 0 && partly.result.candidates == 6, "candidates: bad lines of a good file are skipped (" + std::to_string(partly.result.candidates) + " candidates)");
    proxy::SetStorageDirectory(root);
    for (int i = 1; i <= serial; ++i) fs::remove_all(root / (L"cf-" + std::to_wstring(i)), ignored);
    net::SetTransport(nullptr);
}

// ---- Use of the pool ---------------------------------------------------------------------------------------------
void TestPoolUse() {
    Phase("pool: use");
    ResetState();
    const std::wstring x = L"20.9.9.1:8080", y = L"20.9.9.2:8080", w = L"20.9.9.3:8080", z = L"20.9.9.4:8080";
    proxy::AddForTests({Entry(x, L"FR", false, 100), Entry(y, L"FR", true, 300), Entry(w, L"FR", true, 100, 1), Entry(z, L"DE", true, 50)});
    const auto order = [](std::wstring_view country) {
        std::vector<std::wstring> list;
        for (const proxy::Proxy& p : proxy::Working(country)) list.push_back(p.address);
        return list;
    };
    using List = std::vector<std::wstring>;
    Check(order(L"FR") == List{y, x, w, z}, "use: the preferred country first, then no failure, https, latency");
    Check(order(L"") == List{z, y, x, w}, "use: without a country: no failure, https, latency");
    Check(order(L"fr") == order(L"FR") && order(L"Fr") == order(L"FR"), "use: the country is not case-sensitive");
    Check(order(L"DE") == List{z, y, x, w} && order(L"XX") == order(L""), "use: a country without proxy changes nothing");
    Check(proxy::Count() == 4, "use: four proxies");

    Check(proxy::Pick(L"FR", {}) && proxy::Pick(L"FR", {})->address == y, "use: Pick gives the best proxy");
    Check(proxy::Pick(L"FR", {y}) && proxy::Pick(L"FR", {y})->address == x, "use: Pick leaves out the excluded ones");
    Check(!proxy::Pick(L"FR", {y, x, w, z}).has_value(), "use: Pick gives nothing when all are excluded");
    Check(proxy::Pick(L"", {z}) && proxy::Pick(L"", {z})->address == y, "use: Pick without a country");
    proxy::SetEnabledForTests(false);
    Check(!proxy::Pick(L"FR", {}).has_value() && proxy::Count() == 4, "use: Pick gives nothing when the option is off");
    proxy::SetEnabledForTests(true);

    // failures
    proxy::Report(x, false);
    proxy::Report(x, false);
    Check(proxy::Count() == 4 && ByAddress(proxy::Working())[x].failures == 2, "use: two failures are counted, the proxy stays");
    Check(order(L"FR") == List{y, w, x, z} && order(L"") == List{z, y, w, x}, "use: a proxy with failures ranks after the others");
    proxy::Report(x, true);
    Check(ByAddress(proxy::Working())[x].failures == 0, "use: a success resets the failures");
    proxy::Report(x, false);
    proxy::Report(x, false);
    proxy::Report(x, true);
    proxy::Report(x, false);
    proxy::Report(x, false);
    Check(proxy::Count() == 4, "use: failures that are not consecutive do not remove the proxy");
    proxy::Report(x, false);
    Check(proxy::Count() == 3 && !ByAddress(proxy::Working()).count(x), "use: three consecutive failures remove the proxy");
    proxy::Report(w, false);
    proxy::Report(w, false);
    Check(proxy::Count() == 2 && !ByAddress(proxy::Working()).count(w), "use: failures found by a refresh count too (1 + 2)");
    proxy::Report(L"20.9.9.9:80", false);
    proxy::Report(L"", true);
    proxy::Report(y, true);
    Check(proxy::Count() == 2, "use: reporting an unknown address does nothing");
    const fs::path directory = proxy::StorageDirectory();
    proxy::SetStorageDirectory(directory);
    Check(proxy::Count() == 2 && ByAddress(proxy::Working()).count(y) && ByAddress(proxy::Working()).count(z), "use: the removals are stored");
}

// ---- The relay, seen from a client -------------------------------------------------------------------------------
struct Reply {
    bool connected = false;
    int status = 0; // 0: no complete answer (the connection ended or timed out before the end of the head)
    std::string head, body;
    std::map<std::string, std::string> headers; // lower-case names
    std::string Header(const char* name) const {
        const auto found = headers.find(name);
        return found == headers.end() ? std::string() : found->second;
    }
};

Reply ParseReply(const std::string& raw) {
    Reply reply;
    const size_t end = raw.find("\r\n\r\n");
    if (end == std::string::npos) return reply;
    reply.head = raw.substr(0, end + 4);
    reply.body = raw.substr(end + 4);
    const Head parsed = ParseHead(reply.head); // the status line reads as "method" HTTP/1.1 and "target" 200
    reply.status = parsed.method.compare(0, 5, "HTTP/") == 0 ? std::atoi(parsed.target.c_str()) : 0;
    reply.headers = parsed.headers;
    return reply;
}

// One request on its own connection (the relay answers `Connection: close`), read to the end of the answer.
Reply Ask(unsigned short port, const std::string& request, DWORD timeoutMs = 12000, size_t limit = 64u << 20) {
    SOCKET s = Dial(port, timeoutMs);
    if (s == INVALID_SOCKET) return {};
    SendAll(s, request);
    const std::string raw = ReadAll(s, limit, timeoutMs);
    CloseSocket(s);
    Reply reply = ParseReply(raw);
    reply.connected = true;
    return reply;
}

// What relay::Open gave: http://127.0.0.1:<port>/<token>/<base64url(address)>/<hint>
struct Address {
    unsigned short port = 0;
    std::string token, encoded, hint;
    bool ok = false;
    std::string Path() const { return "/" + token + "/" + encoded + "/" + hint; }
    std::string Host() const { return "127.0.0.1:" + std::to_string(port); }
};

Address ParseAddress(const std::wstring& url) {
    Address a;
    const std::string text = N(url), prefix = "http://127.0.0.1:";
    if (text.compare(0, prefix.size(), prefix) != 0) return a;
    const size_t s1 = text.find('/', prefix.size());
    const size_t s2 = s1 == std::string::npos ? s1 : text.find('/', s1 + 1);
    const size_t s3 = s2 == std::string::npos ? s2 : text.find('/', s2 + 1);
    if (s3 == std::string::npos) return a;
    a.port = static_cast<unsigned short>(std::atoi(text.substr(prefix.size(), s1 - prefix.size()).c_str()));
    a.token = text.substr(s1 + 1, s2 - s1 - 1);
    a.encoded = text.substr(s2 + 1, s3 - s2 - 1);
    a.hint = text.substr(s3 + 1);
    a.ok = a.port != 0 && a.token.size() == 32 && !a.encoded.empty() && !a.hint.empty() && a.hint.find('/') == std::string::npos;
    return a;
}

std::string RelayRequest(const Address& a, const std::string& extra = {}, const char* method = "GET") {
    return std::string(method) + " " + a.Path() + " HTTP/1.1\r\nHost: " + a.Host() + "\r\n" + extra + "\r\n";
}

Reply Via(const std::wstring& url, const std::string& extra = {}, const char* method = "GET", DWORD timeoutMs = 12000, size_t limit = 64u << 20) {
    const Address a = ParseAddress(url);
    return a.ok ? Ask(a.port, RelayRequest(a, extra, method), timeoutMs, limit) : Reply{};
}

std::wstring OpenFor(const std::wstring& url, const wchar_t* country = L"") {
    HRESULT hr = E_FAIL;
    const std::wstring opened = relay::Open(url, country, &hr);
    Check(SUCCEEDED(hr) && ParseAddress(opened).ok, "relay: an address is given for " + N(url) + " (hr " + std::to_string(static_cast<long>(hr)) + ")");
    return opened;
}

// ---- Relay: building blocks --------------------------------------------------------------------------------------
void TestRelayBlocks() {
    Phase("relay: building blocks");
    ResetState();

    const std::pair<std::string, std::string> vectors[] = {
        {"", ""}, {"f", "Zg"}, {"fo", "Zm8"}, {"foo", "Zm9v"}, {"foob", "Zm9vYg"}, {"fooba", "Zm9vYmE"}, {"foobar", "Zm9vYmFy"},
        {std::string("\xFB\xFF", 2), "-_8"}, {std::string("\xFF\xFE\xFD", 3), "__79"}, {std::string(3, '\0'), "AAAA"}};
    for (const auto& [plain, encoded] : vectors) {
        std::string back = "x";
        Check(relay::Base64UrlEncode(plain) == encoded && relay::Base64UrlDecode(encoded, back) && back == plain, "base64url: RFC 4648 vector \"" + encoded + "\"");
    }
    Rng rng(7);
    bool roundTrip = true, reference = true;
    for (size_t size = 0; size < 300; ++size) {
        std::string bytes;
        for (size_t i = 0; i < size; ++i) bytes += static_cast<char>(rng.Below(256));
        const std::string encoded = relay::Base64UrlEncode(bytes);
        std::string back;
        roundTrip = roundTrip && relay::Base64UrlDecode(encoded, back) && back == bytes;
        reference = reference && encoded == RefBase64Url(bytes) && encoded.find_first_of("+/=") == std::string::npos;
    }
    Check(roundTrip && reference, "base64url: 300 random lengths round-trip and match the reference encoder");
    for (const std::string& bad : std::vector<std::string>{"Zg==", "Zg=", "=", "Z", "Zm9vY", "Zh", "Zi", "Zm9v+", "Zm9v/", "Zm 9v", "Zm9v\n", std::string("Zm9\0", 4), "Zm9vYg==", "\xC3\xA9\xC3\xA9"}) {
        std::string back = "x";
        Check(!relay::Base64UrlDecode(bad, back) && back.empty(), "base64url: refused (one text per content): " + Escape(bad));
    }

    const std::pair<const wchar_t*, const char*> hints[] = {
        {L"http://h/a/b/stream.mp3", "stream.mp3"},
        {L"https://h:8080/path/to/Name_1-2.AAC", "Name_1-2.AAC"},
        {L"http://h/", "stream"},
        {L"http://h", "stream"},
        {L"http://h/a/b/", "stream"},
        {L"http://h/live", "live"},
        {L"http://h/a/index.m3u8?token=abc/def.ts#frag", "index.m3u8"},
        {L"http://h/a/b.mp3?x=1", "b.mp3"},
        {L"http://h/a/b.mp3#x/y.ts", "b.mp3"},
        {L"http://h/..hidden", "hidden"},
        {L"http://h/.", "stream"},
        {L"http://h/..", "stream"},
        {L"http://h/a%20b.mp3", "ab.mp3"},
        {L"http://h/a%2Fb.mp3", "ab.mp3"},
        {L"http://h/%", "stream"},
        {L"http://h/%zz", "zz"},
        {L"http://h/caf\x00E9.mp3", "caf.mp3"},
        {L"http://h/a;b=c,d.mp3", "abcd.mp3"},
        {L"http://h/a\\b\\c.mp3", "abc.mp3"},
        {L"http://h/a b.mp3", "ab.mp3"},
    };
    for (const auto& [url, expected] : hints) Check(relay::FileNameHint(url) == expected, "hint: " + N(url) + " -> " + expected);
    {
        const std::string hint = relay::FileNameHint(L"http://h/" + std::wstring(70, L'a') + L".mp3");
        Check(hint.size() == 64 && hint.ends_with(".mp3"), "hint: a long name keeps its end (the extension)");
        bool clean = true;
        Rng names(11);
        for (int i = 0; i < 2000; ++i) {
            std::wstring url = L"http://h/";
            const size_t length = names.Below(90);
            for (size_t j = 0; j < length; ++j) url += static_cast<wchar_t>(names.Below(4) == 0 ? names.Below(0x250) : 0x20 + names.Below(95));
            const std::string h = relay::FileNameHint(url);
            clean = clean && !h.empty() && h.size() <= 64 && h.front() != '.' &&
                    std::all_of(h.begin(), h.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-'; });
        }
        Check(clean, "hint: 2000 random addresses always give a short name of [A-Za-z0-9._-] that does not start with a dot");
    }

    // how the answer of a proxy is judged
    using relay::Judgement;
    struct Case {
        const char* name;
        DWORD status;
        bool authenticate;
        const char* type;
        std::string bytes;
        bool body;
        Judgement expected;
    };
    const std::string audio = Pattern(64, 1);
    const Case cases[] = {
        {"an mp3 stream", 200, false, "audio/mpeg", audio, true, Judgement::Pass},
        {"audio without a type", 200, false, "", audio, true, Judgement::Pass},
        {"octet-stream", 200, false, "application/octet-stream", audio, true, Judgement::Pass},
        {"a transport stream", 200, false, "video/mp2t", std::string("\x47\x40\x00\x10", 4), true, Judgement::Pass},
        {"Ogg", 200, false, "application/ogg", "OggS\0\x02", true, Judgement::Pass},
        {"a partial answer", 206, false, "audio/mpeg", audio, true, Judgement::Pass},
        {"no content", 204, false, "", "", false, Judgement::Pass},
        {"an information status", 101, false, "", "", false, Judgement::Pass},
        {"a redirect that was not followed", 302, false, "", "", false, Judgement::Pass},
        {"a HEAD of audio", 200, false, "audio/mpeg", "", false, Judgement::Pass},
        {"a page", 200, false, "text/html; charset=utf-8", "<html>", true, Judgement::Weak},
        {"a page that says audio/mpeg", 200, false, "audio/mpeg", "<!DOCTYPE html>", true, Judgement::Weak},
        {"a page after a BOM and blanks", 200, false, "audio/mpeg", "\xEF\xBB\xBF \r\n\t<html>", true, Judgement::Weak},
        {"json", 200, false, "application/json", "{\"error\":1}", true, Judgement::Weak},
        {"text", 200, false, "text/plain", "hello", true, Judgement::Weak},
        {"an image", 200, false, "image/gif", "GIF89a", true, Judgement::Weak},
        {"a HEAD of a page", 200, false, "text/html", "", false, Judgement::Weak},
        {"an HLS playlist", 200, false, "application/vnd.apple.mpegurl", "#EXTM3U\n", true, Judgement::Playlist},
        {"an HLS playlist, x-mpegurl in capitals", 200, false, "Application/X-MPEGURL; charset=utf-8", "#EXTM3U\n", true, Judgement::Playlist},
        {"an audio/mpegurl playlist", 200, false, "audio/mpegurl", "#EXTM3U\n", true, Judgement::Playlist},
        {"a playlist served as text", 200, false, "text/plain", "#EXTM3U\n", true, Judgement::Playlist},
        {"a playlist served as octet-stream, with a BOM", 200, false, "application/octet-stream", "\xEF\xBB\xBF#EXTM3U\n", true, Judgement::Playlist},
        {"a HEAD of a playlist", 200, false, "application/x-mpegURL", "", false, Judgement::Playlist},
        {"not found at the origin", 404, false, "text/html", "<html>", true, Judgement::Pass},
        {"unauthorized at the origin", 401, false, "", "", true, Judgement::Pass},
        {"gone", 410, false, "", "", true, Judgement::Pass},
        {"range not satisfiable", 416, false, "", "", true, Judgement::Pass},
        {"bad request", 400, false, "", "", true, Judgement::Weak},
        {"forbidden", 403, false, "text/html", "<html>", true, Judgement::Weak},
        {"too many requests", 429, false, "", "", true, Judgement::Weak},
        {"an internal error", 500, false, "", "", true, Judgement::Weak},
        {"a bad gateway", 502, false, "", "", true, Judgement::Weak},
        {"an overloaded proxy", 503, false, "text/html", "<html>", true, Judgement::Weak},
        {"a gateway time-out", 504, false, "", "", true, Judgement::Weak},
        {"proxy authentication required", 407, false, "", "", true, Judgement::Strong},
        {"a Proxy-Authenticate header on a 200", 200, true, "audio/mpeg", audio, true, Judgement::Strong},
        {"a Proxy-Authenticate header on a 403", 403, true, "", "", true, Judgement::Strong},
    };
    for (const Case& c : cases)
        Check(relay::Judge(c.status, c.authenticate, c.type, c.bytes, c.body) == c.expected, std::string("judgement: ") + c.name);
}

// ---- Relay: playlist rewriting -----------------------------------------------------------------------------------
void TestRelayRewrite() {
    Phase("relay: playlist rewriting");
    ResetState();
    const std::wstring base = L"http://h.test/live/main.m3u8?t=1";
    const std::string prefix = "http://127.0.0.1:1234/0123456789abcdef0123456789abcdef/";
    const auto mapped = [&](const std::string& url, const std::string& hint) { return prefix + RefBase64Url(url) + "/" + hint; };
    const auto rewrite = [&](const std::string& playlist) { return relay::RewritePlaylist(playlist, base, prefix); };

    struct Case {
        const char* name;
        std::string in, out;
    };
    const std::string u1 = mapped("http://h.test/live/seg1.ts", "seg1.ts");
    const Case cases[] = {
        {"a segment", "#EXTM3U\n#EXTINF:4,\nseg1.ts\n", "#EXTM3U\n#EXTINF:4,\n" + u1 + "\n"},
        {"dot segments, absolute paths and protocol-relative links",
         "../up/a.ts\n./f.ts\nsub/h.ts\n/abs/b.ts\n//cdn.test/c.ts\n",
         mapped("http://h.test/up/a.ts", "a.ts") + "\n" + mapped("http://h.test/live/f.ts", "f.ts") + "\n" + mapped("http://h.test/live/sub/h.ts", "h.ts") + "\n" +
             mapped("http://h.test/abs/b.ts", "b.ts") + "\n" + mapped("http://cdn.test/c.ts", "c.ts") + "\n"},
        {"queries are kept, fragments dropped",
         "g.ts?x=1#y\n?x=2\nhttps://secure.test/d.ts#frag\nhttp://h.test/e.ts?a=b&c=d\n",
         mapped("http://h.test/live/g.ts?x=1", "g.ts") + "\n" + mapped("http://h.test/live/main.m3u8?x=2", "main.m3u8") + "\n" + mapped("https://secure.test/d.ts", "d.ts") + "\n" +
             mapped("http://h.test/e.ts?a=b&c=d", "e.ts") + "\n"},
        {"addresses that are not http(s) stay as they are",
         "ftp://h.test/x.ts\nrtmp://h.test/live\ndata:audio/mpeg;base64,AAAA\nfile:///C:/x.ts\njavascript:alert(1)\n\\\\server\\share\\x.ts\n",
         "ftp://h.test/x.ts\nrtmp://h.test/live\ndata:audio/mpeg;base64,AAAA\nfile:///C:/x.ts\njavascript:alert(1)\n\\\\server\\share\\x.ts\n"},
        {"EXT-X-KEY: only the URI changes",
         "#EXT-X-KEY:METHOD=AES-128,URI=\"k.bin?k=1\",IV=0x00000000000000000000000000000001\n",
         "#EXT-X-KEY:METHOD=AES-128,URI=\"" + mapped("http://h.test/live/k.bin?k=1", "k.bin") + "\",IV=0x00000000000000000000000000000001\n"},
        {"EXT-X-KEY without a URI", "#EXT-X-KEY:METHOD=NONE\n", "#EXT-X-KEY:METHOD=NONE\n"},
        {"EXT-X-MAP", "#EXT-X-MAP:URI=\"init.mp4\",BYTERANGE=\"720@0\"\n", "#EXT-X-MAP:URI=\"" + mapped("http://h.test/live/init.mp4", "init.mp4") + "\",BYTERANGE=\"720@0\"\n"},
        {"only the attribute named URI",
         "#EXT-X-MEDIA:TYPE=AUDIO,NAME=\"URI=evil.ts\",URI=\"a.m3u8\",DEFAULT=YES\n",
         "#EXT-X-MEDIA:TYPE=AUDIO,NAME=\"URI=evil.ts\",URI=\"" + mapped("http://h.test/live/a.m3u8", "a.m3u8") + "\",DEFAULT=YES\n"},
        {"a variant: the tag stays, the line after it changes",
         "#EXT-X-STREAM-INF:BANDWIDTH=1,CODECS=\"mp4a.40.2,avc1.4d401e\"\nv.m3u8\n",
         "#EXT-X-STREAM-INF:BANDWIDTH=1,CODECS=\"mp4a.40.2,avc1.4d401e\"\n" + mapped("http://h.test/live/v.m3u8", "v.m3u8") + "\n"},
        {"SERVER-URI",
         "#EXT-X-CONTENT-STEERING:SERVER-URI=\"https://steer.test/api?x=1\",PATHWAY-ID=\"a\"\n",
         "#EXT-X-CONTENT-STEERING:SERVER-URI=\"" + mapped("https://steer.test/api?x=1", "api") + "\",PATHWAY-ID=\"a\"\n"},
        {"preload hint, rendition report, session key, I-frames",
         "#EXT-X-PRELOAD-HINT:TYPE=PART,URI=\"part3.mp4\"\n#EXT-X-RENDITION-REPORT:URI=\"../other/live.m3u8\",LAST-MSN=5\n"
         "#EXT-X-SESSION-KEY:METHOD=AES-128,URI=\"sk.bin\"\n#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=5,URI=\"i.m3u8\"\n",
         "#EXT-X-PRELOAD-HINT:TYPE=PART,URI=\"" + mapped("http://h.test/live/part3.mp4", "part3.mp4") + "\"\n#EXT-X-RENDITION-REPORT:URI=\"" +
             mapped("http://h.test/other/live.m3u8", "live.m3u8") + "\",LAST-MSN=5\n#EXT-X-SESSION-KEY:METHOD=AES-128,URI=\"" + mapped("http://h.test/live/sk.bin", "sk.bin") +
             "\"\n#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=5,URI=\"" + mapped("http://h.test/live/i.m3u8", "i.m3u8") + "\"\n"},
        {"comments and other tags are not touched",
         "#EXTINF:4,URI=\"x.ts\"\n# a comment seg.ts\n#\n#EXT-X-ENDLIST\n#EXT-X-FOO:BYTE-URI=\"a.ts\",X-URI=\"b.ts\"\n",
         "#EXTINF:4,URI=\"x.ts\"\n# a comment seg.ts\n#\n#EXT-X-ENDLIST\n#EXT-X-FOO:BYTE-URI=\"a.ts\",X-URI=\"b.ts\"\n"},
        {"CRLF, blanks around a link, a BOM, no final line end",
         "\xEF\xBB\xBF#EXTM3U\r\n  seg1.ts  \r\n\tseg2.ts\t\r\n\r\n   \r\nseg3.ts",
         "\xEF\xBB\xBF#EXTM3U\r\n  " + u1 + "  \r\n\t" + mapped("http://h.test/live/seg2.ts", "seg2.ts") + "\t\r\n\r\n   \r\n" + mapped("http://h.test/live/seg3.ts", "seg3.ts")},
        {"attributes that are broken stay as they are",
         "#EXT-X-KEY:URI=\"unterminated\n#EXT-X-KEY:URI=seg.ts,METHOD=NONE\n#EXT-X-KEY:URI=,URI=\"\",METHOD=NONE\n#EXT-X-KEY:\n#EXT-X-KEY\n",
         "#EXT-X-KEY:URI=\"unterminated\n#EXT-X-KEY:URI=seg.ts,METHOD=NONE\n#EXT-X-KEY:URI=,URI=\"\",METHOD=NONE\n#EXT-X-KEY:\n#EXT-X-KEY\n"},
        {"a link with a control character or a space stays", std::string("seg\x01.ts\nmy seg.ts\n"), std::string("seg\x01.ts\n") + mapped("http://h.test/live/my%20seg.ts", "myseg.ts") + "\n"},
        {"empty", "", ""},
        {"line ends only", "\n\r\n\n", "\n\r\n\n"},
    };
    for (const Case& c : cases) {
        const std::string out = rewrite(c.in);
        Check(out == c.out, std::string("rewrite: ") + c.name + (out == c.out ? "" : " -> " + Escape(out, 400)));
    }
    Check(rewrite(std::string(100000, 'a') + "\n") == std::string(100000, 'a') + "\n", "rewrite: a link that is too long stays as it is");

    // properties over random playlists: nothing but the links changes, every new link is a relay address of an http(s) target
    const std::vector<std::string> vocabulary = {
        "#EXTM3U", "#EXTINF:4,", "#EXT-X-ENDLIST", "# comment", "", "  ", "seg1.ts", "../a/seg2.ts?x=1#f", "http://h.test/abs.ts", "https://s.test/x.m3u8", "//cdn.test/y.ts", "/root.ts",
        "ftp://h.test/a.ts", "data:text/plain,hi", "#EXT-X-KEY:METHOD=AES-128,URI=\"key.bin\"", "#EXT-X-MAP:URI=\"init.mp4\"", "#EXT-X-MEDIA:TYPE=AUDIO,URI=\"audio.m3u8\",NAME=\"a,b\"",
        "#EXT-X-STREAM-INF:BANDWIDTH=1,CODECS=\"a,b\"", "#EXT-X-FOO:URI=\"x.ts\"", "#EXT-X-KEY:URI=\"", "#EXT-X-KEY:URI=\"\"", "#EXT-X-I-FRAME-STREAM-INF:URI=\"i.m3u8\",BANDWIDTH=2",
        "http://127.0.0.1:80/secret", "http://10.0.0.1/x.ts", "\xEF\xBB\xBF", "seg\x01.ts", "a b.ts"};
    Rng rng(21);
    bool newlines = true, comments = true, decodes = true, repeatable = true;
    for (int round = 0; round < 400; ++round) {
        std::string playlist;
        const size_t lines = rng.Below(30);
        for (size_t i = 0; i < lines; ++i) {
            playlist += vocabulary[rng.Below(vocabulary.size())];
            playlist += rng.Below(3) == 0 ? "\r\n" : "\n";
        }
        if (rng.Below(4) == 0) playlist = Mutate(playlist, rng);
        const std::string out = rewrite(playlist);
        const auto count = [](const std::string& text, char c) { return std::count(text.begin(), text.end(), c); };
        newlines = newlines && count(out, '\n') == count(playlist, '\n') && count(out, '\r') == count(playlist, '\r');
        repeatable = repeatable && out == rewrite(playlist);
        // the lines that are not links: identical
        size_t from = 0, at = 0;
        std::vector<std::string> before, after;
        const std::string* const texts[] = {&playlist, &out};
        for (const std::string* text : texts) {
            std::vector<std::string>& lines2 = text == &playlist ? before : after;
            for (from = 0; from <= text->size();) {
                at = text->find('\n', from);
                if (at == std::string::npos) at = text->size();
                lines2.push_back(text->substr(from, at - from));
                from = at + 1;
            }
        }
        if (before.size() == after.size()) {
            for (size_t i = 0; i < before.size(); ++i) {
                const std::string& b = before[i];
                const std::string trimmed = b.substr(0, b.find_last_not_of(" \t\r") + 1);
                const bool tag = trimmed.find_first_not_of(" \t") != std::string::npos && trimmed[trimmed.find_first_not_of(" \t")] == '#';
                const size_t first = trimmed.find_first_not_of(" \t");
                if ((tag && trimmed.compare(first, 7, "#EXT-X-") != 0) || first == std::string::npos) comments = comments && after[i] == b;
                for (size_t found = after[i].find(prefix); found != std::string::npos; found = after[i].find(prefix, found + 1)) {
                    const size_t start = found + prefix.size(), slash = after[i].find('/', start);
                    std::string target;
                    decodes = decodes && slash != std::string::npos && relay::Base64UrlDecode(after[i].substr(start, slash - start), target) &&
                              (target.compare(0, 7, "http://") == 0 || target.compare(0, 8, "https://") == 0) && target.find('#') == std::string::npos &&
                              std::all_of(target.begin(), target.end(), [](char c) { return c > ' ' && c < 0x7F; });
                }
            }
        } else {
            comments = false;
        }
    }
    Check(newlines && comments && decodes && repeatable,
          std::string("rewrite: 400 random playlists: line ends kept") + (newlines ? "" : " [NO]") + ", other lines unchanged" + (comments ? "" : " [NO]") +
              ", every new link decodes to an http(s) address without fragment" + (decodes ? "" : " [NO]") + ", deterministic" + (repeatable ? "" : " [NO]"));

    // linear time: a 2 MB playlist
    std::string big = "#EXTM3U\n";
    for (int i = 0; big.size() < (2u << 20); ++i) big += "#EXTINF:4,\nsegment-" + std::to_string(i) + ".ts?token=abcdef\n";
    const ULONGLONG start = Now();
    const std::string rewritten = rewrite(big);
    Check(rewritten.size() > big.size() && Now() - start < 3000, "rewrite: a 2 MB playlist is rewritten in linear time (" + std::to_string(Now() - start) + " ms)");
}

// ---- Relay: parsing the request of a client ----------------------------------------------------------------------
void TestRelayParse() {
    Phase("relay: request parser");
    ResetState(); // the private-target switch is off: loopback and private literals are refused
    const unsigned port = 4321;
    const std::string host = "Host: 127.0.0.1:4321\r\n";
    const std::string tok(32, 'a');
    const auto path = [&](const std::string& address, const std::string& hint = "/stream.mp3") { return "/" + tok + "/" + RefBase64Url(address) + hint; };
    const std::string good = path("http://example.org/live.mp3?x=1");
    const auto get = [&](const std::string& target, const std::string& headers = {}, const std::string& method = "GET", const std::string& version = "HTTP/1.1") {
        return method + " " + target + " " + version + "\r\n" + host + headers + "\r\n";
    };
    const auto withHost = [&](const std::string& value) { return "GET " + good + " HTTP/1.1\r\nHost: " + value + "\r\n\r\n"; };
    const auto code = [&](const std::string& text) {
        relay::Request r;
        return relay::ParseRequest(text, port, r);
    };

    struct Case {
        std::string name, text;
        int expected;
    };
    std::vector<Case> cases;
    const auto add = [&](std::string name, std::string text, int expected) { cases.push_back({std::move(name), std::move(text), expected}); };

    add("a plain GET", get(good), 0);
    add("a HEAD", get(good, {}, "HEAD"), 0);
    add("HTTP/1.0", get(good, {}, "GET", "HTTP/1.0"), 0);
    add("lower-case header names", "GET " + good + " HTTP/1.1\r\nhost: 127.0.0.1:4321\r\n\r\n", 0);
    add("blanks around the Host", "GET " + good + " HTTP/1.1\r\nHost:   127.0.0.1:4321  \r\n\r\n", 0);
    add("a query on the relay address", get(good + "?x=1"), 0);
    add("without a hint", get("/" + tok + "/" + RefBase64Url("http://example.org/live.mp3")), 0);
    add("an empty hint", get("/" + tok + "/" + RefBase64Url("http://example.org/live.mp3") + "/"), 0);
    add("Content-Length: 0", get(good, "Content-Length: 0\r\n"), 0);
    add("other headers", get(good, "Accept: */*\r\nUser-Agent: test\r\nConnection: keep-alive\r\nCache-Control: no-cache\r\n"), 0);
    add("an https target", get(path("https://example.org/x.m3u8")), 0);
    add("a port in the target", get(path("http://example.org:8080/a")), 0);
    add("an address of 8000 characters", get(path("http://example.org/" + std::string(8000 - 19, 'a'))), 0);

    for (const char* method : {"POST", "PUT", "DELETE", "OPTIONS", "PATCH", "TRACE", "get", "Get", "PROPFIND"}) add(std::string("method ") + method, get(good, {}, method), 405);
    add("CONNECT", "CONNECT example.org:443 HTTP/1.1\r\n" + host + "\r\n", 400);
    add("an absolute-form target", get("http://127.0.0.1:4321" + good), 400);
    add("an asterisk target", get("*", {}, "OPTIONS"), 400);
    for (const char* version : {"HTTP/2.0", "HTTP/1.2", "HTTP/0.9", "http/1.1", "HTTP/1.1x", "HTTP/1", "1.1", ""}) add(std::string("version ") + version, get(good, {}, "GET", version), 400);
    add("no version", "GET " + good + "\r\n" + host + "\r\n", 400);
    add("two spaces", "GET  " + good + " HTTP/1.1\r\n" + host + "\r\n", 400);
    add("a fourth part", "GET " + good + " HTTP/1.1 extra\r\n" + host + "\r\n", 400);
    add("tabs", "GET\t" + good + "\tHTTP/1.1\r\n" + host + "\r\n", 400);
    add("an empty method", " " + good + " HTTP/1.1\r\n" + host + "\r\n", 400);
    add("a method with a bad character", "G(T " + good + " HTTP/1.1\r\n" + host + "\r\n", 400);
    add("a control character in the target", get(good + "\x01"), 400);
    add("a high byte in the target", get(good + "\xC3\xA9"), 400);
    add("DEL in the target", get(good + "\x7F"), 400);
    add("no end of head", "GET " + good + " HTTP/1.1\r\n" + host, 400);
    add("lines ended by LF only", "GET " + good + " HTTP/1.1\nHost: 127.0.0.1:4321\n\n", 400);
    add("a second request behind the first", get(good) + get(good), 400);
    add("a body behind the head", get(good) + "hello", 400);
    add("empty", "", 400);
    add("only the blank line", "\r\n\r\n", 400);

    add("a header without a colon", get(good, "NoColon\r\n"), 400);
    add("a space in a header name", get(good, "Bad Name: x\r\n"), 400);
    add("a space before the colon", get(good, "X-A : x\r\n"), 400);
    add("an empty header name", get(good, ": x\r\n"), 400);
    add("a folded header", get(good, "X-A: 1\r\n  continued\r\n"), 400);
    add("a tab-folded header", get(good, "X-A: 1\r\n\tcontinued\r\n"), 400);
    add("NUL in a value", get(good, std::string("X-A: a\0b\r\n", 10)), 400);
    add("a control character in a value", get(good, "X-A: a\x01" "b\r\n"), 400);
    add("DEL in a value", get(good, "X-A: a\x7F" "b\r\n"), 400);
    add("Transfer-Encoding", get(good, "Transfer-Encoding: chunked\r\n"), 400);
    add("Content-Length: 5", get(good, "Content-Length: 5\r\n"), 400);
    add("Content-Length: abc", get(good, "Content-Length: abc\r\n"), 400);
    add("two Host headers", "GET " + good + " HTTP/1.1\r\n" + host + "host: 127.0.0.1:4321\r\n\r\n", 400);
    add("no Host", "GET " + good + " HTTP/1.1\r\n\r\n", 400);
    add("HTTP/1.0 without Host", "GET " + good + " HTTP/1.0\r\n\r\n", 400);
    add("a POST with a Transfer-Encoding: the head is judged first", get(good, "Transfer-Encoding: chunked\r\n", "POST"), 400);

    add("an Origin header", get(good, "Origin: http://evil.test\r\n"), 403);
    add("Origin: null", get(good, "Origin: null\r\n"), 403);
    add("an Origin header in capitals", get(good, "ORIGIN: x\r\n"), 403);
    add("an empty Origin", get(good, "Origin:\r\n"), 403);
    add("an Origin without a Host: the Origin is refused first", "GET " + good + " HTTP/1.1\r\nOrigin: x\r\n\r\n", 403);
    add("a POST with an Origin: the method is judged first", get(good, "Origin: x\r\n", "POST"), 405);
    for (const char* value : {"localhost:4321", "127.0.0.1", "127.0.0.1:4322", "127.0.0.1:432", "evil.test:4321", "127.0.0.1:4321.evil.test", "[::1]:4321", "127.0.0.1:04321",
                              "127.0.0.1:4321:4321", "127.0.0.2:4321", "0.0.0.0:4321", "", "LOCALHOST:4321"})
        add(std::string("Host: ") + value, withHost(value), 403);

    const char* refused[] = {"http://127.0.0.1/x", "http://127.0.0.1:4321/x", "http://localhost/x", "http://localhost./x", "http://[::1]/", "http://[::ffff:127.0.0.1]/", "http://10.0.0.1/",
                             "http://192.168.1.1/", "http://172.16.5.4/", "http://169.254.169.254/latest/meta-data/", "http://100.64.0.1/", "http://0.0.0.0/", "http://2130706433/",
                             "http://0x7f.0.0.1/", "http://127.1/", "http://017700000001/", "http://printer.local/", "http://intranet/", "http://a.internal/",
                             "http://user:pw@example.org/", "http://user@example.org/", "http://example.org:25/", "http://example.org:3306/", "http://example.org:0/",
                             "http://example.org:99999/", "ftp://example.org/x", "file:///C:/Windows/win.ini", "javascript:alert(1)", "gopher://example.org/", "ws://example.org/",
                             "example.org/x", "http:example.org", "http://example.org\\@127.0.0.1/", "http:///x", "http://", "https://[fe80::1]/", "http://[2001:db8::1]/",
                             "http://224.0.0.1/", "http://255.255.255.255/", "http://198.51.100.7/", "http://203.0.113.9/"};
    for (const char* address : refused) add(std::string("target ") + address, get(path(address)), 403);

    add("a path of one segment", get("/"), 404);
    add("a path of one word", get("/x"), 404);
    add("the token alone", get("/" + tok), 404);
    add("the token and a slash", get("/" + tok + "/"), 404);
    add("a short token", get("/" + tok.substr(1) + "/" + RefBase64Url("http://example.org/") + "/s"), 404);
    add("a long token", get("/" + tok + "a/" + RefBase64Url("http://example.org/") + "/s"), 404);
    add("a token in capitals", get("/" + std::string(32, 'A') + "/" + RefBase64Url("http://example.org/") + "/s"), 404);
    add("a token that is not hexadecimal", get("/" + std::string(32, 'g') + "/" + RefBase64Url("http://example.org/") + "/s"), 404);
    add("a percent-encoded token", get("/%61" + tok.substr(1) + "/" + RefBase64Url("http://example.org/") + "/s"), 404);
    add("no token", get("//" + RefBase64Url("http://example.org/") + "/s"), 404);
    add("a segment too many", get(good + "/more"), 404);
    add("padding in the address", get("/" + tok + "/" + RefBase64Url("http://example.org/a") + "=/s"), 404);
    add("an address that is not base64url", get("/" + tok + "/!!!!/s"), 404);
    add("a non-canonical address", get("/" + tok + "/Zh/s"), 404);
    add("an address with control characters", get(path("http://example.org/\x01")), 404);
    add("an address with a high byte", get(path("http://example.org/\xC3\xA9")), 404);
    add("an address with a space", get(path("http://example.org/a b")), 404);
    add("an address that is too long", get(path("http://example.org/" + std::string(8000, 'a'))), 404);
    add("an encoded address that is far too long", get("/" + tok + "/" + std::string(12000, 'A') + "/s"), 404);

    const std::string bare = get(good, "X-Pad: \r\n");
    const size_t room = 16 * 1024 - bare.size();
    add("a head of exactly 16 KB", get(good, "X-Pad: " + std::string(room, 'a') + "\r\n"), 0);
    add("a head of 16 KB and one byte", get(good, "X-Pad: " + std::string(room + 1, 'a') + "\r\n"), 431);
    add("a head of 64 KB", get(good, "X-Pad: " + std::string(64 * 1024, 'a') + "\r\n"), 431);

    for (const Case& c : cases) {
        const int got = code(c.text);
        Check(got == c.expected, "parse: " + c.name + " -> " + std::to_string(got) + " (expected " + std::to_string(c.expected) + ")");
    }

    // what a good request yields
    {
        relay::Request r;
        Check(relay::ParseRequest(get(good, "Range: bytes=10-20\r\nIcy-MetaData: 1\r\n"), port, r) == 0 && r.url == L"http://example.org/live.mp3?x=1" && r.token == tok && !r.head &&
                  r.range == "bytes=10-20" && r.icy,
              "parse: address, token, Range and Icy-MetaData of a request");
        Check(relay::ParseRequest(get(good, {}, "HEAD"), port, r) == 0 && r.head && r.range.empty() && !r.icy, "parse: a HEAD request");
        Check(relay::ParseRequest(get(path("http://example.org/live.mp3?x=1", "/other-hint.aac")), port, r) == 0 && r.url == L"http://example.org/live.mp3?x=1", "parse: the hint is ignored");
        for (const char* range : {"bytes=0-", "bytes=-500", "bytes=0-0,5-9", "bytes=1- 5"}) {
            relay::Request q;
            Check(relay::ParseRequest(get(good, std::string("Range: ") + range + "\r\n"), port, q) == 0 && q.range == range, std::string("parse: a valid Range: ") + range);
        }
        for (const std::string& range : std::vector<std::string>{"bytes=", "bytes=5", "bytes=a-b", "items=0-5", "Bytes=0-5", "0-5", "bytes=0-5;evil", "bytes=0-5\x01", std::string(80, '1'), "bytes=" + std::string(70, '1')}) {
            relay::Request q;
            Check(relay::ParseRequest(get(good, "Range: " + range + "\r\n"), port, q) == (range.find('\x01') != std::string::npos ? 400 : 0) && q.range.empty(),
                  "parse: a Range that is not passed on: " + Escape(range, 40));
        }
        relay::Request q;
        Check(relay::ParseRequest(get(good, "Range: bytes=0-5\r\nRange: bytes=7-9\r\n"), port, q) == 0 && q.range == "bytes=0-5", "parse: the first valid Range wins");
        for (const char* icy : {"0", "2", "yes", "11", "true", ""}) {
            relay::Request n;
            Check(relay::ParseRequest(get(good, std::string("Icy-MetaData: ") + icy + "\r\n"), port, n) == 0 && !n.icy, std::string("parse: Icy-MetaData: ") + icy + " is not passed on");
        }
        relay::Request z;
        Check(relay::ParseRequest(get(good, "Icy-MetaData:   1   \r\n"), port, z) == 0 && z.icy, "parse: Icy-MetaData: 1 with blanks");
    }

    // fuzz: whatever is received, a status of the list and a request that holds the invariants
    const auto holds = [&](const relay::Request& r) {
        return r.token.size() == 32 && std::all_of(r.token.begin(), r.token.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) && !r.url.empty() && r.url.size() <= relay::kMaxUrlBytes &&
               SUCCEEDED(net::CheckProxyTarget(r.url)) && std::all_of(r.url.begin(), r.url.end(), [](wchar_t c) { return c > L' ' && c < 0x7F; }) &&
               (r.range.empty() || (r.range.compare(0, 6, "bytes=") == 0 && r.range.size() <= 70));
    };
    Rng rng(99);
    std::vector<std::string> corpus;
    for (const Case& c : cases) corpus.push_back(c.text);
    bool statuses = true, invariants = true, accepted = false;
    std::string bad;
    const ULONGLONG start = Now();
    for (int i = 0; i < 40000; ++i) {
        std::string text = rng.Below(10) == 0 ? std::string() : Mutate(corpus[rng.Below(corpus.size())], rng);
        if (rng.Below(20) == 0) { // random bytes, completed to a head
            text.assign(rng.Below(300), '\0');
            for (char& c : text) c = static_cast<char>(rng.Below(256));
            text += "\r\n\r\n";
        }
        relay::Request r;
        const int result = relay::ParseRequest(text, port, r);
        const bool known = result == 0 || result == 400 || result == 403 || result == 404 || result == 405 || result == 431;
        if (!known && bad.empty()) bad = Escape(text, 200);
        statuses = statuses && known;
        if (result == 0) {
            accepted = true;
            const bool ok = holds(r);
            if (!ok && bad.empty()) bad = Escape(text, 200);
            invariants = invariants && ok;
        }
    }
    Check(statuses && invariants && accepted, "parse: 40000 mutated or random requests: only known statuses, every accepted request holds the invariants " + bad);
    Check(Now() - start < 8000, "parse: the fuzz ran in bounded time (" + std::to_string(Now() - start) + " ms)");

    // a head of 16 KB made of tiny headers is parsed in linear time
    {
        std::string text = "GET " + good + " HTTP/1.1\r\n" + host;
        while (text.size() < 16000) text += "A: b\r\n";
        text += "\r\n";
        const ULONGLONG begin = Now();
        int result = -1;
        for (int i = 0; i < 200; ++i) result = code(text);
        Check(result == 0 && Now() - begin < 3000, "parse: a head of 3000 tiny headers (200 times) takes " + std::to_string(Now() - begin) + " ms");
    }
}

// ---- Relay: helpers of the groups that follow --------------------------------------------------------------------
// Failures counted for a proxy of the pool (-1: it is not in the pool any more).
int Failures(const std::wstring& address) {
    const auto list = ByAddress(proxy::Working());
    const auto found = list.find(address);
    return found == list.end() ? -1 : found->second.failures;
}

Reply Get(const Address& a, const std::string& extra = {}, const char* method = "GET", DWORD timeoutMs = 12000) {
    return Ask(a.port, RelayRequest(a, extra, method), timeoutMs);
}

template <class Condition>
bool WaitFor(Condition&& done, DWORD milliseconds) {
    for (const ULONGLONG end = Now() + milliseconds; Now() < end; Sleep(10))
        if (done()) return true;
    return done();
}

void TestRadioStop(Origin& origin, const fs::path& temp) {
    Phase("stop live recording");
    maximus_studio::download::Progress progress;
    fs::path saved;
    HRESULT hr = E_PENDING;
    std::thread worker([&] {
        hr = maximus_studio::download::RecordRadio(origin.DirectUrl("/stall.mp3"), L"Test FM", temp / L"Radio", progress, saved);
    });
    Check(WaitFor([&] { return progress.done == 2000; }, 5000), "radio: write audio before the stream ends");
    const auto stop = Now();
    progress.cancel.Cancel();
    worker.join();
    Check(Now() - stop < 3000, "radio: stop interrupts a stalled read");
    std::ifstream file(saved, std::ios::binary);
    const std::string bytes(std::istreambuf_iterator<char>(file), {});
    Check(hr == S_OK && bytes == Pattern(2000, 4), "radio: stop publishes the received bytes, not an empty file");
}

bool IsLowerHex32(const std::string& text) {
    return text.size() == 32 && std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// True when the one listener of this process on `port` is bound to 127.0.0.1 (never 0.0.0.0: no firewall prompt).
bool ListensOnLoopbackOnly(unsigned short port) {
    ULONG size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    std::vector<char> buffer(size + 4096);
    size = static_cast<ULONG>(buffer.size());
    if (GetExtendedTcpTable(buffer.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR) return false;
    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buffer.data());
    int found = 0;
    bool loopback = true;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_TCPROW_OWNER_PID& row = table->table[i];
        if (ntohs(static_cast<u_short>(row.dwLocalPort)) != port || row.dwOwningPid != GetCurrentProcessId()) continue;
        ++found;
        loopback = loopback && row.dwLocalAddr == htonl(INADDR_LOOPBACK);
    }
    return found == 1 && loopback;
}

// ---- Relay: Open -------------------------------------------------------------------------------------------------
void TestRelayOpen(Origin& origin) {
    Phase("relay: open");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    FakeProxy fake;
    FakeProxy secure;
    const std::wstring stream = origin.Url("/stream.mp3");
    HRESULT hr = S_OK;

    // the option is off: nothing starts, whatever the address
    SetPool({fake.Address()});
    proxy::SetEnabledForTests(false);
    std::wstring opened = relay::Open(stream, L"", &hr);
    Check(opened.empty() && hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED), "open: refused while the option is off (ERROR_ACCESS_DENIED)");
    opened = relay::Open(L"ftp://nowhere.test/x", L"", &hr);
    Check(opened.empty() && hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED), "open: the option is checked before anything else");
    Check(relay::Open(stream, L"", nullptr).empty(), "open: an error pointer is not needed");
    Check(!relay::Running() && relay::Port() == 0 && fake.Requests() == 0, "open: no server is started while the option is off");
    proxy::SetEnabledForTests(true);

    // no proxy
    proxy::Clear();
    opened = relay::Open(stream, L"", &hr);
    Check(opened.empty() && hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && !relay::Running(), "open: no working proxy: ERROR_NOT_FOUND, no server started");
    proxy::AddForTests({Entry(fake.Address(), L"DE", false, 20)});
    opened = relay::Open(stream, L"FR", &hr);
    Check(!opened.empty() && SUCCEEDED(hr), "open: a proxy of another country than the preferred one serves anyway");
    relay::Shutdown();

    // addresses that are refused (the loopback switch of the tests is off: it would allow the private ones)
    net::AllowPrivateProxyTargetsForTests(false);
    const std::vector<std::wstring> refused = {
        L"", L"   ", L"stream.mp3", L"//origin.test/x", L"/etc/passwd", L"ftp://origin.test/x", L"file:///C:/Windows/win.ini", L"javascript:alert(1)",
        L"rtsp://origin.test/x", L"mms://origin.test/x", L"rtmp://origin.test/x", L"data:audio/mpeg;base64,AAAA", L"about:blank", L"ws://origin.test/x",
        L"\\\\server\\share\\a.mp3", L"C:\\Music\\a.mp3", L"http://user:pw@origin.test/x", L"http://user@origin.test/x", L"https://user:pw@origin.test/x",
        L"http://origin.test@evil.test/x", L"http://:@origin.test/x", L"http://127.0.0.1/x", L"http://127.0.0.1:8080/x", L"http://localhost/x",
        L"http://LOCALHOST:8080/x", L"http://[::1]/x", L"http://[::ffff:127.0.0.1]/x", L"http://[fe80::1]/x", L"http://[fd00::1]/x", L"http://10.1.2.3/x",
        L"http://192.168.1.10:8000/x", L"http://172.16.0.1/x", L"http://172.31.255.255/x", L"http://169.254.169.254/latest/meta-data/", L"http://100.64.0.1/x",
        L"http://0.0.0.0/x", L"http://2130706433/x", L"http://0x7f.0.0.1/x", L"http://0177.0.0.1/x", L"http://127.1/x", L"http://printer.local/x",
        L"http://nas/x", L"http://router.lan/x", L"http://host.internal/x", L"http://app.localhost/x", L"http://origin.test:25/x", L"http://origin.test:3306/x",
        L"http://origin.test:22/x", L"http://origin.test:445/x", L"http://origin.test:6379/x", L"http://origin.test/a\x01" L"b.mp3",
        L"http://origin.test/a\tb.mp3", L"http://origin.test/\x7F.mp3", L"http://origin.test/" + std::wstring(8000, L'a'), L"http://origin.test/" + std::wstring(40000, L'a')};
    for (const std::wstring& url : refused) {
        hr = S_OK;
        const std::wstring got = relay::Open(url, L"", &hr);
        Check(got.empty() && hr == E_INVALIDARG, "open: refused (E_INVALIDARG): " + Escape(N(url), 70));
    }
    Check(!relay::Running() && fake.Requests() == 0, "open: refused addresses start no server and send nothing");

    // addresses that are given: the shape of the answer
    struct Accepted {
        std::wstring url;
        std::string decoded, hint;
    };
    const std::vector<Accepted> accepted = {
        {origin.Url("/stream.mp3?x=1#frag"), N(origin.Url("/stream.mp3?x=1")), "stream.mp3"},
        {origin.Url("/hls/master.m3u8"), N(origin.Url("/hls/master.m3u8")), "master.m3u8"},
        {L"  http://radio.example.org/live/index.m3u8?token=a%20b  ", "http://radio.example.org/live/index.m3u8?token=a%20b", "index.m3u8"},
        {L"https://radio.example.org:8443/a/b.aac", "https://radio.example.org:8443/a/b.aac", "b.aac"},
        {L"http://radio.example.org/dir/", "http://radio.example.org/dir/", "stream"},
        {L"http://radio.example.org/a b.mp3", "http://radio.example.org/a%20b.mp3", "ab.mp3"},
        {L"http://m\u00FCnchen.de/stream.mp3", "http://xn--mnchen-3ya.de/stream.mp3", "stream.mp3"},
        {L"http://radio.example.org/caf\u00E9.mp3?q=\u00E9", "http://radio.example.org/caf%C3%A9.mp3?q=%C3%A9", "caf.mp3"},
    };
    std::set<std::string> tokens;
    for (const Accepted& c : accepted) {
        hr = E_FAIL;
        const Address a = ParseAddress(relay::Open(c.url, L"", &hr));
        std::string decoded;
        const bool decodes = a.ok && relay::Base64UrlDecode(a.encoded, decoded);
        const std::string label = "open: " + Escape(N(c.url), 60);
        Check(SUCCEEDED(hr) && a.ok && a.port == relay::Port() && relay::Running(), label + " gives an address on the port of the server");
        Check(IsLowerHex32(a.token) && tokens.insert(a.token).second, label + ": a new 128-bit token (32 hexadecimal digits)");
        Check(decodes && decoded == c.decoded, label + ": the address is the web address without its fragment (" + Escape(decoded, 90) + ")");
        Check(a.hint == c.hint, label + ": the hint is " + a.hint + " (expected " + c.hint + ")");
    }
    Check(ListensOnLoopbackOnly(relay::Port()), "open: the server listens on 127.0.0.1 only (never 0.0.0.0)");
    {
        const Address a = ParseAddress(relay::Open(L"http://radio.example.org", L"", &hr));
        std::string decoded;
        Check(a.ok && a.hint == "stream" && relay::Base64UrlDecode(a.encoded, decoded) && decoded.compare(0, 24, "http://radio.example.org") == 0, "open: an address without a path gets the hint \"stream\"");
    }

    // Open from several threads at once
    {
        std::vector<std::thread> threads;
        std::mutex lock;
        std::set<std::string> found;
        std::atomic<int> bad{0};
        for (int t = 0; t < 6; ++t) {
            threads.emplace_back([&] {
                for (int i = 0; i < 40; ++i) {
                    HRESULT h = E_FAIL;
                    const Address a = ParseAddress(relay::Open(stream, L"", &h));
                    if (FAILED(h) || !a.ok) {
                        ++bad;
                        continue;
                    }
                    std::lock_guard guard(lock);
                    found.insert(a.token);
                }
            });
        }
        for (std::thread& t : threads) t.join();
        Check(bad == 0 && found.size() == 240, "open: 240 Opens from 6 threads give 240 different tokens (" + std::to_string(found.size()) + ")");
    }

    // life cycle
    relay::Shutdown();
    relay::Shutdown();
    Check(!relay::Running() && relay::Port() == 0, "open: Shutdown is idempotent");
    net::AllowPrivateProxyTargetsForTests(true);
    SetPool({fake.Address()});
    const Reply again = Via(OpenFor(stream));
    Check(relay::Running() && again.status == 200 && again.body == Origin::StreamBody(false), "open: after a Shutdown the next Open starts the server again");

    // an https address needs a proxy that is known to carry a tunnel
    relay::Shutdown();
    const size_t before = fake.Requests();
    Reply r = Via(OpenFor(L"https://origin.test/stream.mp3"));
    Check(r.status == 502 && fake.Requests() == before, "open: an https address is not sent through a proxy that does not tunnel (502, nothing sent)");
    proxy::Clear();
    proxy::AddForTests({Entry(secure.Address(), L"", true, 20)});
    r = Via(OpenFor(L"https://origin.test/stream.mp3"));
    Check(r.status == 502 && secure.Matching("CONNECT origin.test:443 ") >= 1 && secure.Matching("GET ") == 0,
          "open: an https address is asked for through a CONNECT tunnel, never as a plain request (the fake closes the tunnel: 502)");
    Check(Failures(secure.Address()) <= 1, "open: a failed tunnel counts at most one failure");
}

// ---- Relay: what the server accepts ------------------------------------------------------------------------------
void TestRelayServer(Origin& origin) {
    Phase("relay: server");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    FakeProxy fake;
    SetPool({fake.Address()});
    const Address a = ParseAddress(OpenFor(origin.Url("/stream.mp3")));
    if (!a.ok) return;
    const std::string port = std::to_string(a.port), path = a.Path(), host = "Host: " + a.Host() + "\r\n";
    const auto ask = [&](const std::string& text) { return Ask(a.port, text, 6000); };
    const auto plain = [](const Reply& r) { return r.Header("connection") == "close" && r.Header("content-length") == "0" && r.body.empty(); };
    const auto describe = [](const Reply& r) { return " (status " + std::to_string(r.status) + ")"; };

    for (const char* method : {"POST", "PUT", "DELETE", "OPTIONS", "PATCH", "TRACE", "BREW", "get", "Get"}) {
        const Reply r = ask(std::string(method) + " " + path + " HTTP/1.1\r\n" + host + "\r\n");
        Check(r.status == 405 && r.Header("allow") == "GET, HEAD" && plain(r), std::string("server: ") + method + " is answered 405 with Allow: GET, HEAD" + describe(r));
    }

    std::string upper = a.token;
    for (char& c : upper)
        if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 32);
    const std::vector<std::pair<std::string, std::string>> notFound = {
        {"the root", "/"},
        {"a favicon", "/favicon.ico"},
        {"a token alone", "/" + a.token},
        {"a token and a slash", "/" + a.token + "/"},
        {"another token", "/" + std::string(32, '0') + "/" + a.encoded + "/x"},
        {"an upper-case token", "/" + upper + "/" + a.encoded + "/x"},
        {"a short token", "/" + a.token.substr(1) + "/" + a.encoded + "/x"},
        {"a long token", "/" + a.token + "0/" + a.encoded + "/x"},
        {"no address", "/" + a.token + "//x"},
        {"an address that is not base64url", "/" + a.token + "/!!!!/x"},
        {"a segment too many", a.Path() + "/more"},
        {"a query on the token", "/" + a.token + "?/" + a.encoded + "/x"},
        {"the address as a token", "/" + a.encoded + "/" + a.token + "/x"},
    };
    for (const auto& [name, target] : notFound) {
        const Reply r = ask("GET " + target + " HTTP/1.1\r\n" + host + "\r\n");
        Check(r.status == 404 && plain(r), "server: " + name + " is answered 404" + describe(r));
    }

    const std::vector<std::pair<std::string, std::string>> badHosts = {
        {"another name", "Host: evil.example\r\n"},
        {"localhost", "Host: localhost:" + port + "\r\n"},
        {"no port", "Host: 127.0.0.1\r\n"},
        {"another port", "Host: 127.0.0.1:" + std::to_string(a.port + 1) + "\r\n"},
        {"an IPv6 address", "Host: [::1]:" + port + "\r\n"},
        {"the address as a sub-domain", "Host: 127.0.0.1.evil.example:" + port + "\r\n"},
        {"user information", "Host: evil@127.0.0.1:" + port + "\r\n"},
        {"a trailing dot", "Host: 127.0.0.1.:" + port + "\r\n"},
        {"an empty name", "Host: \r\n"},
        {"a name that rebinds", "Host: rebind.example:" + port + "\r\n"},
    };
    for (const auto& [name, header] : badHosts) {
        const Reply r = ask("GET " + path + " HTTP/1.1\r\n" + header + "\r\n");
        Check(r.status == 403 && plain(r), "server: Host with " + name + " is answered 403 (DNS rebinding)" + describe(r));
    }
    Check(ask("GET " + path + " HTTP/1.1\r\n\r\n").status == 400, "server: no Host header is answered 400");
    Check(ask("GET " + path + " HTTP/1.1\r\n" + host + host + "\r\n").status == 400, "server: two Host headers are answered 400");
    for (const char* origin_header : {"Origin: http://evil.example\r\n", "Origin: null\r\n", "Origin: \r\n", "origin: http://127.0.0.1\r\n"}) {
        const Reply r = ask("GET " + path + " HTTP/1.1\r\n" + host + origin_header + "\r\n");
        Check(r.status == 403 && plain(r), std::string("server: an Origin header is answered 403: ") + Escape(origin_header) + describe(r));
    }
    Check(ask("GET " + path + " HTTP/1.1\r\nHost: evil.example\r\nOrigin: http://evil.example\r\n\r\n").status == 403, "server: Origin and a wrong Host are answered 403");

    Check(ask("GARBAGE\r\n\r\n").status == 400 && ask("\r\n\r\n").status == 400 && ask("GET\r\n\r\n").status == 400, "server: a malformed request line is answered 400");
    Check(ask("GET " + path + " HTTP/1.1\r\n" + host + "Content-Length: 5\r\n\r\nhello").status == 400, "server: a request with a body is answered 400");
    Check(ask("GET " + path + " HTTP/1.1\r\n" + host + "Transfer-Encoding: chunked\r\n\r\n").status == 400, "server: a chunked request is answered 400");
    Check(ask("GET " + path + " HTTP/2.0\r\n" + host + "\r\n").status == 400 && ask("GET " + path + "\r\n" + host + "\r\n").status == 400, "server: another protocol version than 1.0 and 1.1 is answered 400");
    Check(ask("GET " + path + " HTTP/1.1\r\n" + host + " folded: yes\r\n\r\n").status == 400, "server: an obsolete folded header line is answered 400");
    Check(fake.Requests() == 0, "server: no refused request reached a proxy");

    // a valid token does not authorize what the relay refuses to fetch
    net::AllowPrivateProxyTargetsForTests(false);
    for (const char* target : {"http://127.0.0.1/x", "http://localhost/x", "http://10.0.0.5:8080/x", "http://169.254.169.254/latest/meta-data/", "http://[::1]/x",
                               "ftp://origin.test/x", "file:///C:/Windows/win.ini", "http://user:pw@origin.test/x", "http://origin.test:25/x", "https://192.168.0.1/x"}) {
        const Reply r = ask("GET /" + a.token + "/" + RefBase64Url(target) + "/x HTTP/1.1\r\n" + host + "\r\n");
        Check(r.status == 403 && plain(r), std::string("server: the token does not authorize ") + target + describe(r));
    }
    net::AllowPrivateProxyTargetsForTests(true);
    Check(fake.Requests() == 0, "server: nothing was sent to a proxy for them");

    // what is fine
    const Reply http10 = ask("GET " + path + " HTTP/1.0\r\nhost: " + a.Host() + "\r\nuser-agent: test\r\naccept: */*\r\n\r\n");
    Check(http10.status == 200 && http10.body == Origin::StreamBody(false), "server: HTTP/1.0 and lower-case header names are fine");
    const Reply spaced = ask("GET " + path + " HTTP/1.1\r\nHost:    " + a.Host() + "   \r\nAccept:\t*/*\r\n\r\n");
    Check(spaced.status == 200 && spaced.body == Origin::StreamBody(false), "server: blanks around a header value are fine");
    const Reply nameless = ask("GET /" + a.token + "/" + a.encoded + " HTTP/1.1\r\n" + host + "\r\n");
    Check(nameless.status == 200 && nameless.body == Origin::StreamBody(false), "server: the file name hint is optional (it is ignored)");
    Check(fake.Matching("GET http://origin.test") == 3, "server: only the three good requests were sent on");
}

// ---- Relay: the stream -------------------------------------------------------------------------------------------
void TestRelayStream(Origin& origin) {
    Phase("relay: stream");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    FakeProxy fake;
    SetPool({fake.Address()});
    const std::string base = origin.Base();
    const std::wstring stream = OpenFor(origin.Url("/stream.mp3"));
    const std::string whole = Pattern(Origin::kFileBytes, 2);

    {
        const Reply r = Via(stream);
        Check(r.status == 200 && r.body == Origin::StreamBody(false), "stream: the bytes are identical (" + std::to_string(r.body.size()) + " of " + std::to_string(Origin::kStreamBytes) + ")");
        Check(r.Header("content-type") == "audio/mpeg" && r.Header("icy-name") == "Test Radio" && r.Header("connection") == "close", "stream: Content-Type, icy-name and Connection: close come back");
        Check(r.Header("icy-metaint").empty() && r.Header("transfer-encoding").empty() && r.Header("proxy-connection").empty() && r.Header("server").empty(), "stream: nothing else comes back");
        Check(fake.Matching("GET " + base + "/stream.mp3 ") == 1, "stream: the proxy was asked with an absolute-URI request");
        Check(!Has(Lower(origin.LastHead("/stream.mp3")), "icy-metadata"), "stream: Icy-MetaData is asked only when the client asks");
    }
    {
        const Reply r = Via(stream, "Icy-MetaData: 1\r\n");
        Check(r.status == 200 && r.body == Origin::StreamBody(true), "stream: the bytes are identical with the Icy metadata blocks (" + std::to_string(r.body.size()) + " of " + std::to_string(Origin::StreamBody(true).size()) + ")");
        Check(r.Header("icy-metaint") == "2048" && r.Header("icy-br") == "128" && r.Header("icy-name") == "Test Radio", "stream: the icy-* headers come back");
        Check(Has(Lower(origin.LastHead("/stream.mp3")), "icy-metadata: 1"), "stream: Icy-MetaData: 1 reached the origin");
        const std::string block = r.body.substr(2048, 33);
        Check(block.size() == 33 && block[0] == '\x02' && Has(block, "StreamTitle='Artist - Song';"), "stream: the first metadata block sits after 2048 bytes");
        const Reply zero = Via(stream, "Icy-MetaData: 0\r\n");
        Check(zero.status == 200 && !Has(Lower(origin.LastHead("/stream.mp3")), "icy-metadata"), "stream: Icy-MetaData: 0 is not passed on");
    }
    {
        const Reply r = Via(stream, "Cookie: session=abc\r\nAuthorization: Basic dXNlcjpwdw==\r\nProxy-Authorization: Basic eHh4\r\nAccept-Encoding: gzip, br\r\n"
                                    "X-Api-Key: k-123\r\nReferer: http://evil.example/\r\nUser-Agent: Evil/1.0\r\nX-Forwarded-For: 9.9.9.9\r\nIf-None-Match: \"v1\"\r\nConnection: x-client-option\r\n");
        Check(r.status == 200 && r.body == Origin::StreamBody(false), "stream: a request with credentials and other headers is served");
        const std::string atProxy = Lower(fake.HeadMatching("/stream.mp3")), atOrigin = Lower(origin.LastHead("/stream.mp3"));
        for (const char* secret : {"cookie", "session=abc", "authorization", "dxnlcjpwdw", "ehh4", "x-api-key", "k-123", "referer", "evil", "gzip", "br", "x-forwarded-for", "9.9.9.9", "if-none-match"}) {
            const std::string needle = std::string(secret) == "br" ? "accept-encoding" : secret;
            Check(!Has(atProxy, needle) && !Has(atOrigin, needle), std::string("stream: \"") + needle + "\" is not sent on");
        }
        Check(!Has(atProxy, "x-client-option") && !Has(atOrigin, "x-client-option"), "stream: the client's Connection header is not passed on");
    }

    const std::wstring file = OpenFor(origin.Url("/file.mp3"));
    {
        const Reply r = Via(file);
        Check(r.status == 200 && r.body == whole && r.Header("content-length") == "40000", "stream: a file comes with its Content-Length (" + r.Header("content-length") + ")");
        Check(r.Header("accept-ranges") == "bytes" && r.Header("etag") == "\"v1\"", "stream: Accept-Ranges and ETag come back");
    }
    {
        const Reply r = Via(file, "Range: bytes=1000-1999\r\n");
        Check(r.status == 206 && r.body == whole.substr(1000, 1000) && r.Header("content-range") == "bytes 1000-1999/40000" && r.Header("content-length") == "1000", "stream: a Range request gives 206 with Content-Range and exactly the range");
        Check(Has(Lower(origin.LastHead("/file.mp3")), "range: bytes=1000-1999"), "stream: the Range header reached the origin");
        const Reply open = Via(file, "Range: bytes=39000-\r\n");
        Check(open.status == 206 && open.body == whole.substr(39000) && open.Header("content-range") == "bytes 39000-39999/40000", "stream: an open-ended range");
        const Reply suffix = Via(file, "Range: bytes=-500\r\n");
        Check(suffix.status == 206 && suffix.body == whole.substr(39500) && suffix.Header("content-range") == "bytes 39500-39999/40000", "stream: a suffix range");
        const Reply none = Via(file, "Range: bytes=50000-\r\n");
        Check(none.status == 416 && none.Header("content-range") == "bytes */40000" && none.body.empty(), "stream: an impossible range is passed on as 416 with its Content-Range");
        const Reply junk = Via(file, "Range: bytes=abc\r\n");
        Check(junk.status == 200 && junk.body == whole && !Has(Lower(origin.LastHead("/file.mp3")), "range:"), "stream: a Range header that is not one is dropped (full answer)");
    }
    {
        const Reply r = Via(file, {}, "HEAD");
        Check(r.status == 200 && r.body.empty() && r.Header("content-length") == "40000" && r.Header("accept-ranges") == "bytes", "stream: HEAD gives the headers of the file and no body");
        Check(origin.LastHead("/file.mp3").compare(0, 5, "HEAD ") == 0 && fake.Matching("HEAD " + base + "/file.mp3 ") == 1, "stream: HEAD travels as HEAD through the proxy");
        const Reply s = Via(stream, {}, "HEAD");
        Check(s.status == 200 && s.body.empty() && s.Header("content-type") == "audio/mpeg", "stream: HEAD of a stream");
    }

    // what the origin answers is not the proxy's fault; a page where media is expected is
    {
        const Reply r = Via(OpenFor(origin.Url("/nothing")));
        Check(r.status == 404 && r.body == "missing" && Failures(fake.Address()) == 0, "stream: a 404 of the origin is passed on, the proxy is not charged");
        for (const char* path : {"/error.html", "/lies.mp3"}) {
            const Reply page = Via(OpenFor(origin.Url(path)));
            Check(page.status == 502 && page.body.empty(), std::string("stream: ") + path + " (a page, not media) is answered 502");
            Check(Failures(fake.Address()) == 0 && proxy::Count() == 1, std::string("stream: ") + path + " from the only proxy does not charge it (the origin may be at fault)");
        }
    }

    // redirects are followed through the same proxy; the dangerous ones are not
    for (const char* path : {"/redirect", "/redirect-absolute"}) {
        const size_t before = fake.Requests();
        const Reply r = Via(OpenFor(origin.Url(path)));
        Check(r.status == 200 && r.body == Origin::StreamBody(false) && fake.Requests() >= before + 2, std::string("stream: ") + path + " is followed through the proxy");
    }
    for (const char* path : {"/redirect-userinfo", "/redirect-port", "/redirect-ftp", "/redirect-loop"}) {
        const Reply r = Via(OpenFor(origin.Url(path)));
        Check(r.status == 502, std::string("stream: ") + path + " is not followed (502)" + " (status " + std::to_string(r.status) + ")");
    }
    {
        std::string seen;
        for (const std::string& line : fake.Lines()) seen += line + "\n";
        Check(!Has(seen, "user:pw") && !Has(seen, "origin.test:25") && !Has(seen, "ftp:"), "stream: a redirect to user information, a service port or another scheme never reached the proxy");
        Check(fake.Matching("redirect-loop") >= 5 && fake.Matching("redirect-loop") <= 8, "stream: a redirect loop is cut after a few hops (" + std::to_string(fake.Matching("redirect-loop")) + ")");
        Check(Failures(fake.Address()) == 0, "stream: redirects that lead nowhere do not charge the only proxy");
    }

    // the preferred country first
    {
        FakeProxy de, fr;
        proxy::Clear();
        proxy::AddForTests({Entry(de.Address(), L"DE", false, 20), Entry(fr.Address(), L"FR", false, 90)});
        const Reply preferred = Via(OpenFor(origin.Url("/stream.mp3"), L"FR"));
        Check(preferred.status == 200 && fr.Matching("/stream.mp3") == 1 && de.Requests() == 0, "stream: the proxy of the preferred country is used first");
        const Reply fastest = Via(OpenFor(origin.Url("/stream.mp3")));
        Check(fastest.status == 200 && de.Matching("/stream.mp3") == 1 && fr.Matching("/stream.mp3") == 1, "stream: without a preferred country the fastest proxy is used");
    }

    // sessions: the newest are kept
    {
        SetPool({fake.Address()});
        std::vector<Address> sessions;
        for (int i = 0; i < 70; ++i) sessions.push_back(ParseAddress(relay::Open(origin.Url("/stream.mp3"), L"", nullptr)));
        const Reply oldest = Get(sessions.front(), {}, "GET", 6000), newest = Get(sessions.back());
        Check(oldest.status == 404 && newest.status == 200, "stream: at most 64 sessions are kept, the oldest go first (" + std::to_string(oldest.status) + ", " + std::to_string(newest.status) + ")");
        const Reply sixth = Get(sessions[6], {}, "GET", 6000), fifth = Get(sessions[5], {}, "GET", 6000);
        Check(sixth.status == 200 && fifth.status == 404, "stream: exactly the six oldest of 70 are gone (" + std::to_string(fifth.status) + ", " + std::to_string(sixth.status) + ")");
    }
}

// ---- Relay: failover and stickiness ------------------------------------------------------------------------------
void TestRelayFailover(Origin& origin) {
    Phase("relay: failover");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    const std::wstring stream = origin.Url("/stream.mp3"), file = origin.Url("/file.mp3");
    const std::string expected = Origin::StreamBody(false), whole = Pattern(Origin::kFileBytes, 2);
    const auto asked = [](const FakeProxy& f, const char* path = "/stream.mp3") { return f.Matching(path); };
    const auto failures = [](const FakeProxy& f) { return Failures(f.Address()); };

    {
        FakeProxy strong(Mode::ProxyAuth), weak(Mode::Html), good;
        SetPool({strong.Address(), weak.Address(), good.Address()});
        const std::wstring opened = OpenFor(stream);
        const Reply r = Via(opened);
        Check(r.status == 200 && r.body == expected, "failover: a proxy that asks for credentials and one that answers a page are skipped (identical bytes)");
        Check(asked(strong) >= 1 && asked(weak) >= 1 && asked(good) == 1, "failover: each was tried, in the order of the ranking");
        Check(failures(strong) == 1 && failures(weak) == 1 && failures(good) == 0,
              "failover: the broken ones are charged, the one that served is not (" + std::to_string(failures(strong)) + ", " + std::to_string(failures(weak)) + ", " + std::to_string(failures(good)) + ")");
        const size_t strongAsked = asked(strong), weakAsked = asked(weak);
        const Reply again = Via(opened);
        Check(again.status == 200 && again.body == expected && asked(strong) == strongAsked && asked(weak) == weakAsked && asked(good) == 2,
              "failover: the same stream goes straight to the proxy that worked");
    }

    // a stream keeps its proxy (the same exit address) while it works, whatever the ranking says
    {
        FakeProxy a, c;
        SetPool({a.Address(), c.Address()});
        const std::wstring first = OpenFor(stream), second = OpenFor(stream);
        Check(Via(first).status == 200 && asked(a) == 1 && asked(c) == 0, "stickiness: the first stream is served by the best proxy");
        proxy::Report(a.Address(), false);
        proxy::Report(a.Address(), false);
        const Reply other = Via(second);
        Check(other.status == 200 && asked(c) == 1 && asked(a) == 1, "stickiness: a new stream avoids a proxy that failed twice");
        const Reply back = Via(first);
        Check(back.status == 200 && back.body == expected && asked(a) == 2 && asked(c) == 1, "stickiness: the first stream stays on its proxy");
        Check(Failures(a.Address()) == 0, "stickiness: its success clears the failures");
    }

    // at most four proxies are tried
    for (const Mode mode : {Mode::Html, Mode::ProxyAuth}) {
        std::vector<std::unique_ptr<FakeProxy>> bad;
        std::vector<std::wstring> addresses;
        for (int i = 0; i < 4; ++i) {
            bad.push_back(std::make_unique<FakeProxy>(mode));
            addresses.push_back(bad.back()->Address());
        }
        FakeProxy good;
        addresses.push_back(good.Address());
        SetPool(addresses);
        const Reply r = Via(OpenFor(stream));
        int tried = 0, charged = 0;
        for (const auto& f : bad) {
            tried += asked(*f) >= 1;
            charged += failures(*f) == 1;
        }
        const bool strong = mode == Mode::ProxyAuth;
        const std::string label = strong ? "failover: four proxies that ask for credentials: " : "failover: four proxies that answer a page: ";
        Check(r.status == 502 && tried == 4 && asked(good) == 0, label + "four tries, then 502; the fifth proxy is never asked");
        Check(charged == (strong ? 4 : 0), label + (strong ? "each is charged" : "none is charged (the page may be the origin's)") + " (" + std::to_string(charged) + ")");
        if (strong) {
            const Reply next = Via(OpenFor(stream));
            Check(next.status == 200 && asked(good) == 1, "failover: the next stream goes to the proxy that was not charged");
        }
    }

    // a proxy that dies in the middle of a download
    for (const bool reset : {false, true}) {
        FakeProxy killer, good;
        killer.SetBehavior({Mode::Kill, 0, 5000, reset});
        SetPool({killer.Address(), good.Address()});
        const std::wstring opened = OpenFor(file);
        const Reply cut = Via(opened);
        const std::string label = reset ? "failover: a proxy that resets the connection in the middle of a file: " : "failover: a proxy that closes the connection in the middle of a file: ";
        Check(cut.status == 200 && !cut.body.empty() && cut.body.size() < whole.size() && whole.compare(0, cut.body.size(), cut.body) == 0,
              label + "the answer stops there, with what came (" + std::to_string(cut.body.size()) + " bytes)");
        Check(WaitFor([&] { return Failures(killer.Address()) == 1; }, 3000), label + "it is charged (" + std::to_string(Failures(killer.Address())) + ")");
        const Reply next = Via(opened);
        Check(next.status == 200 && next.body == whole && asked(good, "/file.mp3") == 1, label + "the next request of the stream is served in full by another proxy");
    }

    // proxies that hang up, send garbage or say nothing
    {
        FakeProxy closer(Mode::CloseAtOnce), good;
        SetPool({closer.Address(), good.Address()});
        const Reply r = Via(OpenFor(stream));
        Check(r.status == 200 && r.body == expected && asked(closer) >= 1, "failover: a proxy that hangs up is skipped");
        Check(failures(closer) == 1 && failures(good) == 0, "failover: it is charged once, when another one served");
    }
    {
        FakeProxy garbage(Mode::Garbage), good;
        SetPool({garbage.Address(), good.Address()});
        const Reply r = Via(OpenFor(stream));
        Check(r.status == 200 && r.body == expected && asked(garbage) >= 1, "failover: a proxy that sends garbage is skipped");
        Check(failures(garbage) == 1 && failures(good) == 0, "failover: it is charged once, when another one served (" + std::to_string(failures(garbage)) + ")");
        SetPool({garbage.Address()});
        const Reply alone = Via(OpenFor(stream));
        Check(alone.status == 502 && alone.body.empty() && Failures(garbage.Address()) <= 1, "failover: nobody else to ask: 502");
    }
    {
        const std::wstring dead = DeadAddress();
        FakeProxy good;
        SetPool({dead, good.Address()});
        const ULONGLONG start = Now();
        const Reply r = Via(OpenFor(stream), {}, "GET", 20000);
        const ULONGLONG took = Now() - start;
        Check(r.status == 200 && r.body == expected && took < 15000, "failover: a dead proxy (nothing listens) is skipped (" + std::to_string(took) + " ms)");
        Check(Failures(dead) == 1 && failures(good) == 0, "failover: it is charged at once (" + std::to_string(Failures(dead)) + ")");
    }
    {
        FakeProxy stalled(Mode::Stall), good;
        SetPool({stalled.Address(), good.Address()});
        relay::SetTimeoutsForTests(700, 700);
        const ULONGLONG start = Now();
        const Reply r = Via(OpenFor(stream), {}, "GET", 15000);
        const ULONGLONG took = Now() - start;
        relay::SetTimeoutsForTests(0, 0);
        Check(r.status == 200 && r.body == expected && took < 6000, "failover: a proxy that never answers is given up after the first-byte time (" + std::to_string(took) + " ms)");
        Check(failures(stalled) == 1 && failures(good) == 0, "failover: and charged");
    }
}

// ---- Relay: HLS --------------------------------------------------------------------------------------------------
std::vector<std::string> LinksIn(const std::string& text, const std::string& prefix) {
    std::vector<std::string> links;
    for (size_t pos = text.find(prefix); pos != std::string::npos; pos = text.find(prefix, pos + 1)) {
        const size_t end = text.find_first_of("\"\r\n", pos);
        links.push_back(text.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
    }
    return links;
}

void TestRelayHls(Origin& origin) {
    Phase("relay: hls");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    FakeProxy a, b;
    SetPool({a.Address(), b.Address()});
    const Address m = ParseAddress(OpenFor(origin.Url("/hls/master.m3u8")));
    if (!m.ok) return;
    const std::string prefix = "http://127.0.0.1:" + std::to_string(m.port) + "/" + m.token + "/";
    const auto link = [&](const std::string& path, const char* hint) { return prefix + RefBase64Url(N(origin.Url(path))) + "/" + hint; };
    const auto fetch = [&](const std::string& url, const char* method = "GET") {
        const Address x = ParseAddress(W(url));
        return x.ok ? Get(x, {}, method) : Reply{};
    };

    const std::string wantMaster =
        "#EXTM3U\n#EXT-X-VERSION:3\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"English, stereo\",URI=\"" + link("/hls/audio/en.m3u8?lang=en", "en.m3u8") + "\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=128000,CODECS=\"mp4a.40.2,avc1.4d401e\",AUDIO=\"aud\"\n" + link("/hls/media.m3u8", "media.m3u8") + "\n"
        "#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=50000,URI=\"" + link("/hls/iframe.m3u8", "iframe.m3u8") + "\"\n";
    const std::string wantMedia =
        "#EXTM3U\r\n#EXT-X-VERSION:3\r\n#EXT-X-TARGETDURATION:4\r\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"" + link("/hls/key.bin?k=1", "key.bin") + "\",IV=0x00000000000000000000000000000001\r\n"
        "#EXT-X-MAP:URI=\"" + link("/hls/init.mp4", "init.mp4") + "\"\r\n"
        "#EXTINF:4.0,\r\n" + link("/hls/seg1.ts", "seg1.ts") + "\r\n"
        "#EXTINF:4.0,\r\n" + link("/hls/seg2.ts?x=1", "seg2.ts") + "\r\n"
        "#EXTINF:4.0,\r\n" + link("/hls/seg3.ts", "seg3.ts") + "\r\n"
        "#EXT-X-ENDLIST\r\n";

    const Reply master = Get(m);
    Check(master.status == 200 && master.body == wantMaster, "hls: the master playlist is rewritten, the rest is unchanged byte for byte");
    Check(master.Header("content-type") == "application/vnd.apple.mpegurl" && master.Header("content-length") == std::to_string(wantMaster.size()),
          "hls: the content type is kept and Content-Length is the length of the rewritten playlist");
    if (master.body != wantMaster) Note("master got:\n" + master.body + "\nexpected:\n" + wantMaster);

    const Reply media = fetch(link("/hls/media.m3u8", "media.m3u8"));
    Check(media.status == 200 && media.body == wantMedia, "hls: the media playlist (CRLF; relative, absolute, root-relative and URI= references) is rewritten for the same token");
    Check(Lower(media.Header("content-type")) == "application/x-mpegurl" && media.Header("content-length") == std::to_string(wantMedia.size()), "hls: its content type and length");
    if (media.body != wantMedia) Note("media got:\n" + media.body + "\nexpected:\n" + wantMedia);

    for (int n = 1; n <= 3; ++n) {
        const std::string name = "seg" + std::to_string(n) + ".ts";
        const Reply segment = fetch(link("/hls/" + name + (n == 2 ? "?x=1" : ""), name.c_str()));
        Check(segment.status == 200 && segment.body == Origin::Segment(n) && segment.Header("content-type") == "video/mp2t", "hls: " + name + " arrives unchanged through its relay address");
    }
    const Reply key = fetch(link("/hls/key.bin?k=1", "key.bin")), init = fetch(link("/hls/init.mp4", "init.mp4"));
    Check(key.status == 200 && key.body == std::string(16, '\x7B') && init.status == 200 && init.body.size() == 24, "hls: the key and the init segment arrive unchanged");
    Check(Has(origin.LastHead("/hls/seg2.ts"), "GET /hls/seg2.ts?x=1 ") && !Has(origin.LastHead("/hls/seg2.ts"), "frag"), "hls: a query string is kept and a fragment never leaves the relay");
    const std::vector<std::string> seenByA = a.Lines();
    Check(std::none_of(seenByA.begin(), seenByA.end(), [](const std::string& line) { return Has(line, "#"); }), "hls: no fragment was sent to the proxy");
    Check(a.Matching("/hls/") == 7 && b.Requests() == 0, "hls: the playlists, the segments and the key all went through one proxy (" + std::to_string(a.Matching("/hls/")) + ")");

    // the proxy of a stream does not change when the ranking does
    SetPool({b.Address(), a.Address()});
    const Reply again = fetch(link("/hls/seg1.ts", "seg1.ts"));
    Check(again.status == 200 && a.Matching("/hls/") == 8 && b.Requests() == 0, "hls: a stream stays on its proxy when another one becomes the best");
    const Reply other = Via(OpenFor(origin.Url("/hls/master.m3u8")));
    Check(other.status == 200 && b.Matching("/hls/master.m3u8") == 1 && a.Matching("/hls/") == 8, "hls: a new stream takes the best proxy");

    // HEAD of a playlist: the length would be the one of the original
    const Reply head = Get(m, {}, "HEAD");
    Check(head.status == 200 && head.body.empty() && head.Header("content-length").empty() && head.Header("content-type") == "application/vnd.apple.mpegurl",
          "hls: HEAD of a playlist has no Content-Length and no body");

    // a playlist that says it is text
    {
        const Address p = ParseAddress(OpenFor(origin.Url("/hls/plain.m3u8")));
        const std::string pre = "http://127.0.0.1:" + std::to_string(p.port) + "/" + p.token + "/";
        const std::string want = "#EXTM3U\n#EXTINF:1,\n" + pre + RefBase64Url(N(origin.Url("/hls/seg1.ts"))) + "/seg1.ts\n";
        const Reply r = Get(p);
        Check(r.status == 200 && r.body == want && r.Header("content-type") == "text/plain", "hls: a playlist is recognised by its first bytes when the type says text");
    }

    // a hostile playlist: the references to the local network are mapped like the others and refused when asked for
    {
        origin.Set("/hls/evil.m3u8", "application/vnd.apple.mpegurl",
                   "#EXTM3U\n#EXT-X-KEY:METHOD=AES-128,URI=\"http://192.168.1.1/key\"\n"
                   "#EXTINF:4,\nhttp://127.0.0.1/x.ts\n#EXTINF:4,\nhttp://localhost:8080/x.ts\n#EXTINF:4,\nhttp://10.0.0.5/x.ts\n"
                   "#EXTINF:4,\nhttp://169.254.169.254/latest/meta-data/\n#EXTINF:4,\nftp://origin.test/x.ts\n#EXTINF:4,\nfile:///C:/Windows/win.ini\n"
                   "#EXTINF:4,\nhttp://user:pw@origin.test/x.ts\n#EXTINF:4,\nrtmp://origin.test/live\n#EXT-X-ENDLIST\n");
        const Address e = ParseAddress(OpenFor(origin.Url("/hls/evil.m3u8")));
        const std::string pre = "http://127.0.0.1:" + std::to_string(e.port) + "/" + e.token + "/";
        const Reply r = Get(e);
        const std::vector<std::string> links = LinksIn(r.body, pre);
        Check(r.status == 200 && links.size() == 5, "hls: the five http references without user information are mapped (" + std::to_string(links.size()) + ")");
        if (links.size() != 5) Note("evil playlist became:\n" + r.body);
        Check(Has(r.body, "\nftp://origin.test/x.ts\n") && Has(r.body, "\nfile:///C:/Windows/win.ini\n") && Has(r.body, "\nrtmp://origin.test/live\n") &&
                  Has(r.body, "\nhttp://user:pw@origin.test/x.ts\n"),
              "hls: the references of other schemes and the one with user information stay as they are (never sent to a proxy)");
        const size_t sentA = a.Requests(), sentB = b.Requests();
        net::AllowPrivateProxyTargetsForTests(false);
        int refused = 0;
        for (const std::string& url : links) refused += fetch(url).status == 403;
        net::AllowPrivateProxyTargetsForTests(true);
        Check(refused == 5 && a.Requests() == sentA && b.Requests() == sentB, "hls: asking for any of them is refused (403) and nothing reaches a proxy (" + std::to_string(refused) + ")");
    }

    // a playlist that is too big to rewrite
    {
        std::string big = "#EXTM3U\n";
        while (big.size() < (2u << 20) + 4096) big += "#EXTINF:1,\nseg1.ts\n";
        origin.Set("/hls/big.m3u8", "application/vnd.apple.mpegurl", big);
        const Reply r = Via(OpenFor(origin.Url("/hls/big.m3u8")));
        Check(r.status == 502 && r.body.empty() && Failures(a.Address()) == 0 && Failures(b.Address()) == 0, "hls: a playlist over 2 MB is refused (502) without charging the proxy");
    }
}

// ---- Relay: limits and life cycle --------------------------------------------------------------------------------
void TestRelayLimits(Origin& origin) {
    Phase("relay: limits");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    FakeProxy fake;
    SetPool({fake.Address()});
    const Address a = ParseAddress(OpenFor(origin.Url("/stream.mp3")));
    if (!a.ok) return;
    const std::string expected = Origin::StreamBody(false), host = "Host: " + a.Host() + "\r\n";

    // a client that never ends its request keeps a place for 5 s at most, however slowly it sends
    std::atomic<int> slowStatus{-1};
    std::atomic<ULONGLONG> slowTook{0};
    std::thread slowClient([&] {
        SOCKET s = Dial(a.port, 4000);
        if (s == INVALID_SOCKET) return;
        SetTimeout(s, 50);
        const ULONGLONG start = Now();
        std::string got;
        SendAll(s, "GET / HTTP/1.1\r\n");
        for (int i = 0; Now() - start < 12000 && !Has(got, "\r\n\r\n"); ++i) {
            if (i % 6 == 5) SendAll(s, "X");
            char buffer[512];
            const int n = recv(s, buffer, sizeof(buffer), 0);
            if (n > 0) got.append(buffer, static_cast<size_t>(n));
            else if (n == 0 || WSAGetLastError() != WSAETIMEDOUT) break;
        }
        slowTook = Now() - start;
        slowStatus = ParseReply(got).status;
        CloseSocket(s);
    });

    // eight connections at most
    Sleep(300);
    std::vector<SOCKET> idle;
    for (int i = 0; i < 7; ++i) idle.push_back(Dial(a.port));
    Sleep(500);
    {
        SOCKET ninth = Dial(a.port, 3000);
        const ULONGLONG start = Now();
        const Reply turned = ParseReply(ReadAll(ninth, 4096, 3000));
        const ULONGLONG took = Now() - start;
        CloseSocket(ninth);
        Check(turned.status == 503 && turned.Header("retry-after") == "1" && took < 1500,
              "limits: the ninth connection is turned away at once (503, Retry-After: 1) (" + std::to_string(turned.status) + ", " + std::to_string(took) + " ms)");
    }
    for (SOCKET& s : idle) CloseSocket(s);
    idle.clear();
    Sleep(500);
    {
        const Reply served = Get(a);
        Check(served.status == 200 && served.body == expected, "limits: closed connections free their places while the slow client still waits");
    }

    // the head of a request: 16 KB at most
    {
        const Reply noEnd = Ask(a.port, "GET /" + std::string(20000, 'a'), 6000);
        Check(noEnd.status == 431, "limits: 20 KB without the end of the head are answered 431 (" + std::to_string(noEnd.status) + ")");
        std::string head = "GET " + a.Path() + " HTTP/1.1\r\n" + host + "X-Pad: ";
        head += std::string(16384 - head.size() - 4, 'a') + "\r\n\r\n";
        const Reply edge = Ask(a.port, head, 6000);
        Check(head.size() == 16384 && edge.status == 200 && edge.body == expected, "limits: a head of exactly 16 KB is fine (" + std::to_string(edge.status) + ")");
        head.insert(head.size() - 4, "a");
        const Reply over = Ask(a.port, head, 6000);
        Check(over.status == 431, "limits: one byte more is answered 431 (" + std::to_string(over.status) + ")");
        const Reply many = Ask(a.port, "GET " + a.Path() + " HTTP/1.1\r\n" + host + [] { std::string pad; for (int i = 0; i < 1000; ++i) pad += "X-" + std::to_string(i) + ": 1234567890\r\n"; return pad; }() + "\r\n", 6000);
        Check(many.status == 431, "limits: many small headers count the same (" + std::to_string(many.status) + ")");
    }

    // the option turned off stops the relay, whatever the token
    {
        const size_t before = fake.Requests();
        proxy::SetEnabledForTests(false);
        const Reply off = Get(a);
        proxy::SetEnabledForTests(true);
        Check(off.status == 403 && fake.Requests() == before, "limits: turning the option off stops the relay at once (403, nothing sent to a proxy)");
        Check(Get(a).status == 200, "limits: turned on again it serves again");
    }

    // a client that goes away ends the upstream stream and gives its connection back
    {
        const Address live = ParseAddress(OpenFor(origin.Url("/live.mp3")));
        const int closedBefore = origin.liveClosed;
        SOCKET s = Dial(live.port, 6000);
        SendAll(s, RelayRequest(live));
        const std::string got = ReadAll(s, 4000, 6000);
        CloseSocket(s);
        Check(got.size() >= 4000 && Has(got, "HTTP/1.1 200"), "limits: a live stream has no end (" + std::to_string(got.size()) + " bytes read)");
        Check(WaitFor([&] { return origin.liveClosed > closedBefore; }, 5000), "limits: a client that goes away ends the upstream stream");
        Check(WaitFor([] { return proxy::ActiveConnections() == 0; }, 3000), "limits: and its connection is free again (" + std::to_string(proxy::ActiveConnections()) + " in use)");
    }

    slowClient.join();
    Check(slowStatus == 408 && slowTook >= 4500 && slowTook <= 9000, "limits: a head that takes more than 5 s is answered 408 (" + std::to_string(slowStatus.load()) + " after " + std::to_string(slowTook.load()) + " ms)");

    // Shutdown with connections in every state
    {
        SetPool({fake.Address()});
        fake.SetPathBehavior("/hang", {Mode::Stall});
        const Address hang = ParseAddress(OpenFor(origin.Url("/hang"))), live = ParseAddress(OpenFor(origin.Url("/live.mp3"))), stall = ParseAddress(OpenFor(origin.Url("/stall.mp3")));
        const int closedBefore = origin.liveClosed, openedBefore = origin.liveOpened;
        std::vector<SOCKET> clients;
        for (int i = 0; i < 3; ++i) clients.push_back(Dial(a.port, 4000)); // silent
        SOCKET reader = Dial(a.port, 6000);                                   // reads a little, then stops reading
        SendAll(reader, RelayRequest(live));
        const size_t read = ReadAll(reader, 3000, 6000).size();
        clients.push_back(reader);
        SOCKET stalled = Dial(a.port, 6000); // the origin stops after 2000 bytes
        SendAll(stalled, RelayRequest(stall));
        const ULONGLONG stallStart = Now();
        const size_t part = ReadAll(stalled, 1500, 6000).size();
        const ULONGLONG partMs = Now() - stallStart;
        clients.push_back(stalled);
        SOCKET waiting = Dial(a.port, 6000); // the proxy never answers
        SendAll(waiting, RelayRequest(hang));
        clients.push_back(waiting);
        Sleep(1000);
        Check(read >= 3000, "limits: a live stream flows (" + std::to_string(read) + " bytes)");
        Check(part >= 1500 && partMs < 3000, "limits: the first bytes of a stream that then goes quiet arrive at once, not when a buffer is full (" + std::to_string(part) + " bytes in " + std::to_string(partMs) + " ms)");
        Step("shutdown with open connections");
        const ULONGLONG start = Now();
        relay::Shutdown();
        const ULONGLONG took = Now() - start;
        Step("after the shutdown");
        Check(took < 3000 && !relay::Running() && relay::Port() == 0, "limits: Shutdown with silent, stuck and streaming connections returns at once (" + std::to_string(took) + " ms)");
        Check(WaitFor([] { return proxy::ActiveConnections() == 0; }, 2000), "limits: every connection to a proxy is closed (" + std::to_string(proxy::ActiveConnections()) + " left)");
        ULONGLONG slowest = 0;
        for (SOCKET& c : clients) {
            const ULONGLONG t = Now();
            ReadAll(c, 4u << 20, 1500);
            slowest = std::max<ULONGLONG>(slowest, Now() - t);
            CloseSocket(c);
        }
        Check(slowest < 1400, "limits: every client sees the end of its connection (" + std::to_string(slowest) + " ms)");
        Check(WaitFor([&] { return origin.liveClosed - closedBefore >= origin.liveOpened - openedBefore; }, 3000), "limits: the upstream stream is closed too");
        Check(Failures(fake.Address()) == 0, "limits: the connections that Shutdown cut do not count against the proxy");
        relay::Shutdown();
        Check(!relay::Running(), "limits: a second Shutdown does nothing");
        SetPool({fake.Address()});
        const Reply again = Via(OpenFor(origin.Url("/stream.mp3")));
        Check(relay::Running() && again.status == 200 && again.body == expected, "limits: the next Open starts a new server");
    }

    // Open and Shutdown from several threads
    {
        Step("open and shutdown from several threads");
        std::atomic<bool> stop{false};
        std::atomic<int> opened{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&] {
                while (!stop) {
                    HRESULT hr = S_OK;
                    if (!relay::Open(origin.Url("/stream.mp3"), L"", &hr).empty()) ++opened;
                    Sleep(1);
                }
            });
        }
        for (int i = 0; i < 12; ++i) {
            Sleep(30);
            relay::Shutdown();
        }
        stop = true;
        for (std::thread& t : threads) t.join();
        relay::Shutdown();
        Check(!relay::Running() && opened > 12, "limits: Open and Shutdown from several threads do not hang (" + std::to_string(opened.load()) + " Opens)");
    }
}

// ---- Relay: Probe ------------------------------------------------------------------------------------------------
void TestRelayProbe(Origin& origin) {
    Phase("relay: probe");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    using Kind = relay::ProbeResult::Kind;
    relay::ProbeResult r;

    {
        FakeProxy p1, p2, p3, p4;
        SetPool({p1.Address(), p2.Address(), p3.Address(), p4.Address()});
        const bool found = relay::Probe(origin.Url("/stream.mp3"), L"", r);
        Check(found && r.media && r.kind == Kind::Stream && r.proxy == p1.Address() && r.tries == 1 && r.status == 200 && r.error == S_OK && r.latencyMs < 5000,
              "probe: MPEG audio is found through the best proxy (tries " + std::to_string(r.tries) + ", status " + std::to_string(r.status) + ")");
        Check(Has(Lower(origin.LastHead("/stream.mp3")), "icy-metadata: 1"), "probe: the request asks for Icy metadata");
        Check(relay::Probe(origin.Url("/hls/master.m3u8"), L"", r) && r.media && r.kind == Kind::Hls, "probe: an HLS master playlist");
        Check(relay::Probe(origin.Url("/hls/media.m3u8"), L"", r) && r.media && r.kind == Kind::Hls, "probe: an HLS media playlist (AES-128 can be played)");
        Check(relay::Probe(origin.Url("/icy-odd.mp3"), L"", r) && r.media && r.kind == Kind::Icy, "probe: an Icy stream of a format it does not know");
        origin.Set("/hls/drm.m3u8", "application/vnd.apple.mpegurl",
                   "#EXTM3U\n#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"skd://key\",KEYFORMAT=\"com.apple.streamingkeydelivery\"\n#EXTINF:4,\nseg1.ts\n");
        Check(!relay::Probe(origin.Url("/hls/drm.m3u8"), L"", r) && !r.media && r.kind == Kind::None, "probe: a DRM playlist is not reported as playable");

        const size_t fourth = p4.Requests();
        const bool page = relay::Probe(origin.Url("/error.html"), L"", r);
        Check(!page && !r.media && r.tries == 3 && p4.Requests() == fourth && r.error != S_OK, "probe: a page is tried through three proxies, never four (tries " + std::to_string(r.tries) + ")");
        Check(Failures(p1.Address()) == 0 && Failures(p2.Address()) == 0 && Failures(p3.Address()) == 0, "probe: and no proxy is charged for it (it may be the origin's page)");
        const bool missing = relay::Probe(origin.Url("/nothing"), L"", r);
        Check(!missing && r.tries == 3 && r.status == 404 && Failures(p1.Address()) == 0, "probe: a 404 of the origin is asked through three proxies and charges nobody");
        Check(relay::Probe(origin.Url("/redirect"), L"", r) && r.kind == Kind::Stream, "probe: a redirect is followed");
        Check(!relay::Probe(origin.Url("/redirect-ftp"), L"", r) && !r.media, "probe: a redirect to another scheme is not followed");
    }

    // a proxy in front that breaks
    {
        FakeProxy closer(Mode::CloseAtOnce), html(Mode::Html), auth(Mode::ProxyAuth), good;
        struct Case {
            FakeProxy& first;
            const char* name;
        };
        for (const Case& c : {Case{closer, "hangs up"}, Case{html, "answers a page"}, Case{auth, "asks for credentials"}}) {
            SetPool({c.first.Address(), good.Address()});
            const bool found = relay::Probe(origin.Url("/stream.mp3"), L"", r);
            Check(found && r.tries == 2 && r.proxy == good.Address(), std::string("probe: a proxy that ") + c.name + " is skipped (tries " + std::to_string(r.tries) + ")");
            Check(Failures(c.first.Address()) == 1 && Failures(good.Address()) == 0, std::string("probe: and charged (") + std::to_string(Failures(c.first.Address())) + ")");
        }
    }

    // gates
    {
        FakeProxy good;
        SetPool({good.Address()});
        proxy::SetEnabledForTests(false);
        Check(!relay::Probe(origin.Url("/stream.mp3"), L"", r) && r.error == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) && r.tries == 0 && good.Requests() == 0, "probe: refused while the option is off");
        proxy::SetEnabledForTests(true);
        Check(!relay::Probe(L"ftp://origin.test/x", L"", r) && r.error == E_INVALIDARG && r.tries == 0, "probe: another scheme is refused");
        Check(!relay::Probe(L"http://user:pw@origin.test/x", L"", r) && r.error == E_INVALIDARG && r.tries == 0, "probe: user information is refused");
        net::AllowPrivateProxyTargetsForTests(false);
        Check(!relay::Probe(L"http://192.168.0.10/x", L"", r) && r.error == E_INVALIDARG && r.tries == 0, "probe: a private address is refused");
        net::AllowPrivateProxyTargetsForTests(true);
        Check(!relay::Probe(L"https://origin.test/x", L"", r) && r.error == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && r.tries == 0 && good.Requests() == 0,
              "probe: an https address needs a proxy that carries tunnels (none: ERROR_NOT_FOUND, nothing sent)");
        proxy::Clear();
        Check(!relay::Probe(origin.Url("/stream.mp3"), L"", r) && r.error == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && r.tries == 0, "probe: no proxy at all: ERROR_NOT_FOUND");
    }

    // the preferred country
    {
        FakeProxy de, fr;
        proxy::Clear();
        proxy::AddForTests({Entry(de.Address(), L"DE", false, 20), Entry(fr.Address(), L"FR", false, 90)});
        Check(relay::Probe(origin.Url("/stream.mp3"), L"FR", r) && r.proxy == fr.Address() && r.country == L"FR", "probe: the proxy of the preferred country first");
        Check(relay::Probe(origin.Url("/stream.mp3"), L"", r) && r.proxy == de.Address() && r.country == L"DE", "probe: otherwise the fastest");
    }

    // a stream that never ends is left after its first 4 KB
    {
        FakeProxy good;
        SetPool({good.Address()});
        const int closedBefore = origin.liveClosed;
        const ULONGLONG start = Now();
        const bool found = relay::Probe(origin.Url("/live.mp3"), L"", r);
        const ULONGLONG took = Now() - start;
        Check(found && r.kind == Kind::Stream && took < 3000, "probe: a live stream is recognised by its first bytes (" + std::to_string(took) + " ms)");
        Check(WaitFor([&] { return origin.liveClosed > closedBefore; }, 3000), "probe: and the upstream connection is closed after them");
        Check(WaitFor([] { return proxy::ActiveConnections() == 0; }, 2000), "probe: and the connection to the proxy is free again");
    }
}

// ---- Relay: whatever arrives on the socket -----------------------------------------------------------------------
void TestRelayFuzz(Origin& origin) {
    Phase("relay: fuzz");
    ResetState();
    net::AllowPrivateProxyTargetsForTests(true);
    FakeProxy fake;
    SetPool({fake.Address()});
    const Address s = ParseAddress(OpenFor(origin.Url("/stream.mp3"))), f = ParseAddress(OpenFor(origin.Url("/file.mp3"))), h = ParseAddress(OpenFor(origin.Url("/hls/media.m3u8")));
    if (!s.ok || !f.ok || !h.ok) return;
    const std::vector<std::string> bases = {RelayRequest(s), RelayRequest(s, "Icy-MetaData: 1\r\n"), RelayRequest(f, "Range: bytes=100-200\r\n"), RelayRequest(h),
                                            RelayRequest(f, {}, "HEAD")};
    const std::set<int> allowed = {200, 206, 400, 403, 404, 405, 408, 416, 431, 502, 503};
    Rng rng(0x5EED0042);
    int silent = 0, invalid = 0, slow = 0, unreachable = 0;
    std::string firstInvalid;
    std::map<int, int> byStatus;
    ULONGLONG worst = 0;
    const auto exchange = [&](const std::string& request) -> int {
        SOCKET c = Dial(s.port, 3500);
        if (c == INVALID_SOCKET) {
            ++unreachable;
            return 0;
        }
        SendAll(c, request);
        shutdown(c, SD_SEND);
        const ULONGLONG start = Now();
        const std::string raw = ReadAll(c, 1u << 20, 3500);
        const ULONGLONG took = Now() - start;
        CloseSocket(c);
        worst = std::max(worst, took);
        slow += took >= 3400;
        if (raw.empty()) {
            ++silent;
            return 0;
        }
        const Reply r = ParseReply(raw);
        if (r.status == 0 || !allowed.count(r.status) || raw.compare(0, 9, "HTTP/1.1 ") != 0) {
            if (!invalid++) firstInvalid = Escape(request, 100) + " -> " + Escape(raw, 100);
            return 0;
        }
        ++byStatus[r.status];
        return r.status;
    };
    for (int i = 0; i < 300; ++i) exchange(Mutate(bases[rng.Below(bases.size())], rng));
    for (int i = 0; i < 100; ++i) {
        std::string junk(rng.Below(i % 10 == 0 ? 40000 : 600), '\0');
        for (char& c : junk) c = static_cast<char>(rng.Below(256));
        if (i % 3 == 0) junk = "GET /" + junk;
        if (i % 7 == 0) junk += "\r\n\r\n";
        exchange(junk);
    }

    // Near-valid requests: a good head plus a few headers of a dictionary of ordinary, odd and hostile ones. What the relay
    // must refuse is never answered with a stream, and nothing of it ever reaches a proxy.
    static const char* const names[] = {"Range", "Icy-MetaData", "Origin", "Host", "Accept", "Connection", "Transfer-Encoding", "Content-Length", "User-Agent",
                                        "Cookie", "Authorization", "Proxy-Authorization", "Accept-Encoding", "X-Forwarded-For", "Referer", "If-None-Match",
                                        "Upgrade", "Expect"};
    const std::string longValue(300, 'v'), controlValue("a\x01z", 3);
    const std::string values[] = {"", "1", "0", "bytes=0-", "bytes=10-20", "bytes=-5", "bytes=5-1", "bytes=0-0,5-9", "bytes=abc", "bytes=99999999999999999999-",
                                  "chunked", "gzip", "*/*", longValue, controlValue, "http://evil.test", "null", "127.0.0.1:1", "keep-alive", "close", "100-continue"};
    const char* const methods[] = {"GET", "GET", "GET", "HEAD", "HEAD", "POST", "PUT", "DELETE", "OPTIONS", "CONNECT", "get", "TRACE", "G ET"};
    int wrong = 0, served = 0;
    std::string firstWrong;
    for (int i = 0; i < 600; ++i) {
        const Address& target = i % 3 == 0 ? s : (i % 3 == 1 ? f : h);
        const std::string method = methods[rng.Below(std::size(methods))];
        const int version = rng.Below(6) == 0 ? 0 : (rng.Below(20) == 0 ? 9 : 1);
        bool refuse = (method != "GET" && method != "HEAD") || version == 9;
        std::string request = method + " " + target.Path() + (version == 0 ? " HTTP/1.0" : (version == 9 ? " HTTP/9.9" : " HTTP/1.1")) + "\r\n";
        if (rng.Below(15) != 0) request += "Host: " + target.Host() + "\r\n";
        else refuse = true;
        for (size_t n = rng.Below(6); n > 0; --n) {
            const std::string name = names[rng.Below(std::size(names))], value = values[rng.Below(std::size(values))], lower = Lower(name);
            const bool bareLineFeed = rng.Below(25) == 0;
            request += name + ": " + value + (bareLineFeed ? "\n" : "\r\n");
            refuse = refuse || bareLineFeed || lower == "origin" || lower == "host" || lower == "transfer-encoding" || (lower == "content-length" && value != "0") ||
                     Has(value, "\x01");
        }
        request += "\r\n";
        const size_t before = fake.Requests();
        const int status = exchange(request);
        served += status == 200 || status == 206;
        if (refuse && (status == 200 || status == 206 || fake.Requests() != before) && !wrong++) firstWrong = Escape(request, 200);
    }
    std::string spread;
    for (const auto& [status, count] : byStatus) spread += " " + std::to_string(status) + "x" + std::to_string(count);
    Note("1000 hostile requests: silent " + std::to_string(silent) + ", answers" + spread + ", slowest " + std::to_string(worst) + " ms");
    Check(unreachable == 0, "relay fuzz: the server always accepted the connection (" + std::to_string(unreachable) + " refused)");
    Check(invalid == 0, "relay fuzz: every answer is a well-formed answer with a status the relay uses " + firstInvalid);
    Check(slow == 0, "relay fuzz: every exchange ended (the slowest took " + std::to_string(worst) + " ms)");
    Check(wrong == 0, "relay fuzz: a request that must be refused is never served and never reaches a proxy " + firstWrong);
    Check(served > 50 && byStatus[400] + byStatus[404] + byStatus[403] + byStatus[405] > 200, "relay fuzz: both good and bad requests were really exercised (" + std::to_string(served) + " served)");
    const Reply after = Get(s);
    Check(after.status == 200 && after.body == Origin::StreamBody(false) && relay::Running(), "relay fuzz: the relay still serves");
    Check(WaitFor([] { return proxy::ActiveConnections() == 0; }, 3000), "relay fuzz: no connection to a proxy is left open");
}

// ---- --live: a real refresh, real checks and real streams (informational, never part of CTest) --------------------
void LiveGet(const proxy::Proxy& via, const wchar_t* url, const char* what) {
    net::HttpRequest request;
    request.url = url;
    request.proxy = via.address;
    request.accept = L"*/*";
    request.timeoutMs = 8000;
    request.maxBytes = 4096;
    net::HttpResult http;
    const ULONGLONG start = Now();
    const HRESULT hr = net::HttpSend(request, http);
    std::printf("  %-34s hr 0x%08lX, status %lu, %zu bytes in %llu ms %s\n", what, static_cast<unsigned long>(hr), http.status, http.body.size(), Now() - start,
                http.body.empty() ? "" : ("\"" + Escape(http.body, 48) + "\"").c_str());
}

void LiveRelay(const wchar_t* url, const std::wstring& country) {
    relay::ProbeResult probe;
    const ULONGLONG probeStart = Now();
    const bool found = relay::Probe(url, country, probe);
    std::printf("  Probe: %s (kind %d), status %lu, %d proxies tried, %llu ms, 0x%08lX%s\n", found ? "media" : "not media", static_cast<int>(probe.kind), probe.status,
                probe.tries, Now() - probeStart, static_cast<unsigned long>(probe.error), found ? (", through " + N(probe.proxy)).c_str() : "");
    HRESULT hr = S_OK;
    const std::wstring local = relay::Open(url, country, &hr);
    if (local.empty()) {
        std::printf("  Open: refused (0x%08lX)\n", static_cast<unsigned long>(hr));
        return;
    }
    const Address a = ParseAddress(local);
    SOCKET c = a.ok ? Dial(a.port, 5000) : INVALID_SOCKET;
    if (c == INVALID_SOCKET) {
        std::printf("  Open: the relay does not answer\n");
        return;
    }
    SetTimeout(c, 45000);
    const ULONGLONG start = Now();
    SendAll(c, RelayRequest(a, "Icy-MetaData: 1\r\n"));
    const std::string raw = ReadAll(c, 24576, 45000);
    const ULONGLONG took = Now() - start;
    CloseSocket(c);
    const Reply r = ParseReply(raw);
    std::printf("  Relay: status %d, %zu body bytes in %llu ms, content-type \"%s\", icy-name \"%s\"\n", r.status, r.body.size(), took, r.Header("content-type").c_str(),
                r.Header("icy-name").c_str());
    std::printf("         begins with %s\n", Escape(r.body, r.Header("content-type").find("mpegurl") != std::string::npos ? 360 : 64).c_str());
}

void RunLive(const std::wstring& country) {
    std::printf("Free proxy fallback, live run%s\n", country.empty() ? "" : (", preferred country " + N(country)).c_str());
    proxy::SetEnabledForTests(true);
    proxy::Clear();
    proxy::RefreshOptions options;
    options.country = country;
    options.force = true;
    ULONGLONG shown = 0;
    options.progress = [&](const proxy::RefreshProgress& p) {
        if (Now() - shown >= 3000) {
            shown = Now();
            std::printf("  ... %zu planned, %zu tested, %zu working (%s)\n", p.candidates, p.tested, p.working, N(p.source).c_str());
            std::fflush(stdout);
        }
        return true;
    };
    proxy::RefreshResult result;
    const HRESULT hr = proxy::Refresh(options, result);
    std::printf("Refresh: %s (0x%08lX) in %llu ms\n", hr == S_OK ? "completed" : "failed", static_cast<unsigned long>(hr), result.milliseconds);
    for (const proxy::SourceReport& s : result.sources) {
        std::printf("  %-16s %6zu candidates%s, status %lu, 0x%08lX%s\n", N(s.name).c_str(), s.candidates, s.nonHttp ? (" (+" + std::to_string(s.nonHttp) + " socks)").c_str() : "",
                    s.status, static_cast<unsigned long>(s.error), s.cached ? ", cache" : "");
    }
    std::printf("  %zu distinct candidates, %zu tested, %zu working (%zu with https), %zu kept from the last run%s%s\n", result.candidates, result.tested, result.working,
                result.https, result.kept, result.cancelled ? ", cancelled" : "", result.timedOut ? ", time limit reached" : "");
    const std::vector<proxy::Proxy> pool = proxy::Working(country);
    std::printf("Working proxies: %zu\n", pool.size());
    for (size_t i = 0; i < pool.size() && i < 10; ++i)
        std::printf("  %2zu. %-22s %-3s %-9s %5lu ms\n", i + 1, N(pool[i].address).c_str(), N(pool[i].country).c_str(), pool[i].https ? "https" : "http only", pool[i].latencyMs);
    if (pool.empty()) {
        std::printf("No working proxy: nothing more to try.\n");
        return;
    }
    std::printf("Through the best proxy (%s):\n", N(pool.front().address).c_str());
    LiveGet(pool.front(), L"http://www.msftconnecttest.com/connecttest.txt", "http connecttest.txt");
    const auto secure = std::find_if(pool.begin(), pool.end(), [](const proxy::Proxy& p) { return p.https; });
    if (secure == pool.end()) {
        std::printf("  no proxy of the pool carries https (CONNECT)\n");
    } else {
        std::printf("Through the best https proxy (%s):\n", N(secure->address).c_str());
        LiveGet(*secure, L"https://www.gstatic.com/generate_204", "https generate_204 (CONNECT)");
        LiveGet(*secure, L"https://www.example.com/", "https example.com (CONNECT)");
    }
    const wchar_t* const streams[] = {L"http://icecast.radiofrance.fr/franceinfo-midfi.mp3", L"http://radio.hbr1.com:19800/ambient.aac",
                                      L"http://devimages.apple.com/iphone/samples/bipbop/bipbopall.m3u8"};
    for (const wchar_t* url : streams) {
        std::printf("%s\n", N(url).c_str());
        LiveRelay(url, country);
    }
    WaitFor([] { return proxy::ActiveConnections() == 0; }, 3000); // the relay lets go of a connection a moment after its client
    std::printf("Connections through proxies: peak %zu of %zu, open now %zu\n", proxy::PeakConnections(), proxy::kMaxConnections, proxy::ActiveConnections());
}

} // namespace

int main(int argc, char** argv) {
    bool live = false;
    std::wstring liveCountry;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--verbose") g_verbose = true;
        else if (argument == "--live") live = true;
        else if (live && argument.size() == 2) liveCountry = W(argument);
    }
    Winsock winsock;
    if (!winsock.ok) {
        std::fprintf(stderr, "SKIPPED: Winsock cannot start\n");
        return 0;
    }
    const fs::path temp = MakeTempDirectory();
    Watchdog watchdog(live ? 400000 : 110000, temp);
    proxy::SetEnabledForTests(true); // no registry access before the private hive of the registry test
    {
        const fs::path standard = proxy::StorageDirectory(); // before the move below: nothing is read or written yet
        Phase("pool: default folder");
        Check(!standard.empty() && standard.filename() == L"Proxies" && standard.parent_path().filename() == L"MaximusAudio",
              "pool: the default folder is %LOCALAPPDATA%\\MaximusAudio\\Proxies");
    }
    proxy::SetStorageDirectory(temp / L"pool"); // the real folder of the pool is never touched
    if (live) {
        Phase("live");
        RunLive(liveCountry);
        relay::Shutdown();
        proxy::SetEnabledForTests(std::nullopt);
        std::error_code ignored;
        fs::remove_all(temp, ignored);
        return 0;
    }

    {
        Origin origin;
        SOCKET probe = origin.ok() ? Dial(origin.port(), 2000) : INVALID_SOCKET;
        if (probe == INVALID_SOCKET) {
            std::fprintf(stderr, "SKIPPED: the proxy checks need connections to the loopback interface, which this environment denies\n");
            origin.Stop();
            std::error_code ignored;
            fs::remove_all(temp, ignored);
            return 0;
        }
        CloseSocket(probe);

        TestHttpProxy(origin);
        TestRadioStop(origin, temp);
        TestParseFormats();
        TestParseHostile();
        TestPoolGate(origin);
        TestPoolRegistry();
        TestBudget();
        TestProxyChecks();
        TestSourceTable();
        TestRefreshLists(origin);
        TestRefreshHostile(origin);
        TestRefreshLimits(origin);
        TestRefreshStop(origin);
        TestRefreshEmpty(origin);
        TestRefreshKept(origin);
        TestRefreshWire();
        TestPoolFiles();
        TestCandidateFile();
        TestPoolUse();
        TestRelayBlocks();
        TestRelayRewrite();
        TestRelayParse();
        TestRelayOpen(origin);
        TestRelayServer(origin);
        TestRelayStream(origin);
        TestRelayFailover(origin);
        TestRelayHls(origin);
        TestRelayLimits(origin);
        TestRelayProbe(origin);
        TestRelayFuzz(origin);
        Phase("done");
        origin.Stop();
    }

    ResetState();
    proxy::SetEnabledForTests(std::nullopt);
    std::error_code ignored;
    fs::remove_all(temp, ignored);
    if (g_failures) {
        std::fprintf(stderr, "%d of %d checks failed\n", g_failures.load(), g_checks.load());
        return 1;
    }
    std::printf("[OK Proxy] %d checks: proxy requests, candidate parsing, pool, relay and probe verified against loopback proxies.\n", g_checks.load());
    return 0;
}
