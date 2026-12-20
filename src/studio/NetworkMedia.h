#pragma once
// Network places the Player can browse and search: UPnP/DLNA media servers and Windows computers, shared folders and
// mapped drives (implemented in NetworkMedia.cpp). Discover, Browse and Search block and belong on worker threads.
#include <windows.h>

#include <atomic>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::netmedia {

enum class Kind { Upnp, Windows };

// A place to browse: a UPnP/DLNA media server (ContentDirectory service), a Windows computer whose shared folders are
// listed, a shared folder or a mapped network drive.
struct Server {
    Kind kind = Kind::Upnp;
    std::wstring name;
    std::wstring id;       // UPnP: unique device name (UDN); Windows: path of the computer, folder or drive
    std::wstring control;  // UPnP: ContentDirectory control URL
    std::wstring service;  // UPnP: ContentDirectory service type, namespace of its commands
    std::wstring location; // UPnP: description URL
    bool mapped = false;   // Windows: network drive letter
    bool added = false;    // typed by the user
};

// A media item or a folder of a Server: node is what to open for a folder, url what to play for a media item.
struct Entry {
    bool folder = false;
    std::wstring node;  // folder: UPnP container id or Windows path, to open
    std::wstring title;
    std::wstring url;   // media: link or file path to play
    std::wstring artist, album;
    std::wstring place; // file found by a search in a Windows folder: the folder that holds it
    double duration = 0.0;
};

// Most entries kept from one folder listing, and most matches kept from one search; beyond that the result is cut.
inline constexpr size_t kMaxEntries = 5000;
inline constexpr size_t kMaxMatches = 500;
// Result of Browse or Search: the entries, and why the list may be incomplete or empty (truncated, error, message).
struct Listing {
    std::vector<Entry> entries; // folders first, then media
    bool truncated = false;     // a limit was reached: the list is incomplete
    HRESULT error = S_OK;
    std::wstring message;       // what the device answered
};

// Pure functions.
// ContentDirectory service of a UPnP device description; false if the device has none.
bool ParseServer(std::wstring_view xml, std::wstring_view location, Server& server);
// Folders and playable items of a DIDL-Lite document (images, text and other objects are left out).
std::vector<Entry> ParseDidl(std::wstring_view didl);
double ParseDuration(std::wstring_view text); // "H+:MM:SS[.fraction]" in seconds, 0 if malformed
// UPnP search criteria: each word of `text` must be in the title, artist or album, among the properties listed in
// `capabilities` (GetSearchCapabilities); empty if the server can search none of them.
std::wstring SearchCriteria(std::wstring_view capabilities, std::wstring_view text);
// "\\host", "\\host\share" or "\\host\share\folder" from what a user types (also "//host/share" and "smb://host/share").
std::wstring NormalizeShare(std::wstring_view text);
bool IsNetworkPath(std::wstring_view path); // UNC path or file on a mapped network drive
std::wstring Root(const Server& server);    // where browsing starts: UPnP container "0", Windows the path itself
std::wstring Label(const Server& server);
std::wstring ErrorText(const Listing& listing);

// Blocking: call from a worker thread. `cancel` interrupts a long operation.
// UPnP: media servers answering an SSDP search; Windows: mapped drives and computers of the network folder.
std::vector<Server> Discover(Kind kind, std::wstring& error);
Server ShareServer(std::wstring_view normalizedPath);
// Content of a folder (UPnP container id, Windows path); the shared folders of a Windows computer.
Listing Browse(const Server& server, std::wstring_view node, const std::atomic<bool>& cancel);
// Media of a folder and below whose title, artist, album (UPnP) or path (Windows) contain every word of `text`.
Listing Search(const Server& server, std::wstring_view node, std::wstring_view text, const std::atomic<bool>& cancel);

// Tests only: while set, `discovery` answers Discover instead of the network (null restores it).
using Discovery = std::vector<Server> (*)(Kind kind, std::wstring& error);
void SetDiscovery(Discovery discovery);

} // namespace maximus_studio::netmedia
