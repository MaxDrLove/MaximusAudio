#pragma once
// Casting to UPnP/DLNA renderers (smart TVs, speakers) from the Player page, plus the HTTP, SOAP and XML helpers
// that NetworkMedia.cpp reuses to browse media servers. The helpers are pure functions so tests can call them;
// the network functions block, so call them from a worker thread, never from the UI thread.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace maximus_studio::cast {

// Streams from online services (YouTube, SoundCloud, Twitch) are not cast: only their official players can play them.
// For wireless display (Miracast) the player opens the Windows Cast pane.
inline constexpr wchar_t kCastSettingsUri[] = L"ms-settings-connectabledevices:devicediscovery";
inline constexpr wchar_t kMediaRenderer[] = L"urn:schemas-upnp-org:device:MediaRenderer:1";
inline constexpr wchar_t kMediaServer[] = L"urn:schemas-upnp-org:device:MediaServer:1";
inline constexpr wchar_t kAvTransport[] = L"urn:schemas-upnp-org:service:AVTransport:1";

// A cast target found by Discover.
struct Renderer {
    std::wstring name;     // friendlyName
    std::wstring udn;      // unique identifier (uuid:...)
    std::wstring location; // description URL
    std::wstring control;  // AVTransport control URL
};

// Escapes the five XML special characters of a text or attribute value.
std::wstring XmlEscape(std::wstring_view text);
// The five predefined entities and numeric references replaced (&amp; &#39; &#x4E2D;), CDATA sections kept as text; an
// unknown reference is left as written.
std::wstring XmlUnescape(std::wstring_view text);

// A start tag found by NextXmlElement, with its content.
struct XmlElement {
    std::wstring_view name; // as asked for (case and namespace prefix of the document ignored)
    std::wstring_view tag;  // start tag without the angle brackets: name and attributes
    std::wstring_view body; // raw content up to the element's own closing tag; empty for <name/>
    size_t end = 0;         // just after the element
};
// The next element at or after `from` whose name is one of `names`. Comments, CDATA sections, processing instructions and
// quoted attribute values (which may contain '>') are skipped, and elements of the same name nest.
bool NextXmlElement(std::wstring_view xml, size_t from, std::initializer_list<std::wstring_view> names, XmlElement& element);
// Value of an attribute of a start tag, unescaped; empty if missing.
std::wstring XmlAttribute(std::wstring_view tag, std::wstring_view name);
// Text of the first <tag> element, unescaped and trimmed (a namespace prefix is accepted: <s:tag>); empty if missing.
std::wstring XmlText(std::wstring_view xml, std::wstring_view tag);
// UPnP description: name, UDN and AVTransport control URL (relative to URLBase or to the description).
bool ParseDescription(std::wstring_view xml, std::wstring_view location, Renderer& renderer);
// LOCATION URL of an SSDP response (header name is case-insensitive); empty otherwise.
std::wstring SsdpLocation(std::string_view response);
std::wstring MimeType(std::wstring_view link, bool video); // from the extension; video/mp4 or audio/mpeg otherwise
// DIDL-Lite metadata of an item: title, UPnP class (audio, video or live radio) and protocolInfo.
std::wstring Didl(std::wstring_view title, std::wstring_view url, std::wstring_view mime, bool live);
// SOAP command of a UPnP `service` (its type is the namespace of the command), AVTransport by default.
std::string SoapEnvelope(std::wstring_view action, const std::vector<std::pair<std::wstring, std::wstring>>& arguments,
                         std::wstring_view service = kAvTransport);
// Range header "bytes=a-b", "bytes=a-" or "bytes=-n" for a file of `size` bytes.
bool ParseRange(std::string_view value, uint64_t size, uint64_t& first, uint64_t& last);

// Network (blocking: call from a worker thread).
// SSDP search for one device type: distinct LOCATION URLs of the devices that answered within `waitMs`.
std::vector<std::wstring> Search(std::wstring_view target, int waitMs, std::wstring& error);
// (location, description XML) of each URL that answered, read in parallel: a silent device does not delay the others.
std::vector<std::pair<std::wstring, std::wstring>> ReadDescriptions(const std::vector<std::wstring>& locations);
// SOAP command on the local network (no proxy). `response` receives the reply; on a fault `error` holds the device's message.
HRESULT SoapCall(std::wstring_view control, std::wstring_view service, std::wstring_view action,
                 const std::vector<std::pair<std::wstring, std::wstring>>& arguments, size_t maxBytes, std::wstring& response,
                 std::wstring& error);
// Full discovery: SSDP search for media renderers, then their descriptions; devices without an AVTransport service
// are dropped (renderers are also de-duplicated and sorted by name). Play starts a stream on a renderer and Stop ends it.
std::vector<Renderer> Discover(int waitMs, std::wstring& error);
HRESULT Play(const Renderer& renderer, std::wstring_view url, std::wstring_view title, std::wstring_view mime, bool live,
             std::wstring& error);
HRESULT Stop(const Renderer& renderer, std::wstring& error);

// Single-file server: http://<local address>:<port>/<token>/<name>, running only while casting.
class FileServer {
public:
    FileServer() = default;
    ~FileServer() { Close(); }
    FileServer(const FileServer&) = delete;
    FileServer& operator=(const FileServer&) = delete;

    // `peer`: IP address (or name) of the device; the server listens on the local interface that reaches it.
    HRESULT Serve(const std::filesystem::path& file, std::wstring_view peer, std::wstring& url);
    void Close();
    bool Serving() const { return listener_ != ~uintptr_t{0}; }

private:
    void Accept();
    void Answer(uintptr_t client);

    std::filesystem::path file_;
    std::string path_, mime_;
    uintptr_t listener_ = ~uintptr_t{0};
    std::atomic<bool> stop_{false};
    std::thread acceptor_;
    std::mutex lock_;
    std::vector<std::thread> workers_;
    std::vector<uintptr_t> clients_;
    bool winsock_ = false;
};

} // namespace maximus_studio::cast
