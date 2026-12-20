#pragma once
// Update of the radio lists. Radio Browser (radio-browser.info) knows the stations and whether ITS servers could play
// them; an update asks again from this computer, which is what matters: a station blocked in the country of the user, a
// stream the player cannot open, a link that died since the last check. Synchronous and long (the streams are
// tested): call it off the UI thread.
#include "IptvUpdate.h"
#include "MediaLinks.h"

#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::radio {

// Questions to the Radio Browser servers: the one that answered last first, then up to three others.
class Directory {
public:
    // `servers` empty: the public servers (media::RadioBrowserServers, looked up on first use). `preferred`: tried first.
    explicit Directory(std::vector<std::wstring> servers = {}, std::wstring preferred = {});
    // The stations of `path` (media::StationsPath, or "/json/stations/byuuid?uuids=..."), at most `limit`.
    HRESULT Get(std::wstring_view path, size_t limit, std::vector<media::Station>& stations, const std::atomic<bool>* cancel = nullptr);
    const std::wstring& Server() const { return answered_; } // the last one that answered; empty before

private:
    std::vector<std::wstring> servers_;
    bool resolved_;
    std::wstring answered_;
};

// The name of a station without what changes between listings: case, accents' composition, punctuation, "HD".
std::wstring StationKey(const media::Station& station);

struct Result {
    // Search: the stations that answered, once each. Refresh: every saved station, once each, with the new link of the
    // ones that moved; the ones with no working link stay as they were (and are also in `lost`).
    std::vector<media::Station> stations;
    std::vector<media::Station> lost;     // Refresh: no longer answer, and the directory knows no other link
    size_t tested = 0;                    // links tested, the other links of a station that moved included
    size_t dead = 0;                      // Search: stations that did not answer; Refresh: lost.size()
    size_t replaced = 0;                  // Refresh: stations whose link changed
    size_t duplicates = 0;                // the same stream, or the same station listed twice
    HRESULT error = S_OK;                 // the directory could not be reached (Refresh: at least one lookup failed)
    bool cancelled = false;
    std::wstring server;                  // the directory server that answered
};

// A search of the directory (`path`: media::StationsPath): its stations, at most `limit`, are tested and only those
// that answer are kept, once each. `changed` is called from the test threads after each link.
Result Search(const std::wstring& path, size_t limit, Directory& directory, iptv::UpdateProgress& progress,
              const std::function<void()>& changed = {});

// The stations saved by the user: each link is tested; a station that does not answer is asked again of the directory
// (by its uuid, else by its name): the link that works replaces the old one, and a station with none is listed in
// `lost` (nothing is removed here: the caller decides).
Result Refresh(const std::vector<media::Station>& stations, Directory& directory, iptv::UpdateProgress& progress,
               const std::function<void()>& changed = {});

} // namespace maximus_studio::radio
