#pragma once
// Update of a channel list: its sources (IptvLists.h) are read and merged, every link is tested, and the list keeps once
// each channel that answered with playable media. Synchronous and long (minutes for the largest lists): call it off the
// UI thread.
#include "IptvLists.h"
#include "MediaLinks.h"

#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::iptv {

// The first bytes of a response are audio or video: MPEG-TS, ID3 (packed audio), an MP4 box, an ADTS or MPEG audio frame,
// Ogg, FLAC, Matroska/WebM or FLV. Text (an error page, a list) never is.
bool IsMediaSample(std::string_view bytes);

// An M3U or HLS list met while testing a link.
struct Manifest {
    bool media = false;     // media playlist (#EXT-X-TARGETDURATION): the links are segments
    bool encrypted = false; // AES-128 segments: their bytes cannot be recognized
    bool drm = false;       // SAMPLE-AES or a DRM key system (Widevine, PlayReady, FairPlay): the player cannot open it
    std::vector<std::wstring> links; // variants, channels or segments, resolved against the address of the list
};
bool ReadManifest(std::wstring_view text, std::wstring_view base, Manifest& manifest); // false: not an #EXTM3U list

std::wstring ChannelKey(std::wstring_view title); // the name without markers, quality, case, spaces or punctuation
std::wstring LinkKey(std::wstring_view link);     // the same stream over http and https, host in any case

// The link answers with playable media: a sample of the stream, the first (else the last) segment of its HLS playlist,
// a DASH manifest. A web page (YouTube, Dailymotion) answers when it exists, a file when it exists. rtsp and mms links
// cannot be tested: they count as dead.
enum class Verdict { Dead, Stream, Hls, EncryptedHls, Dash, WebPage, File };
Verdict ProbeChannel(const std::wstring& link, const std::atomic<bool>& cancel);

struct UpdateProgress {
    std::atomic<bool> cancel{false};
    std::atomic<size_t> done{0}, total{0}; // links tested; total stays 0 while the lists are read
};
struct UpdateResult {
    std::vector<media::Entry> channels; // in the order of the sources
    size_t sources = 0;                 // lists read
    HRESULT error = S_OK;               // the first list that could not be read (a missing optional list is no error)
    size_t tested = 0, dead = 0, duplicates = 0;
    bool cancelled = false;
};
// Tests every link with ProbeChannel: 16 at a time, 6 at most on one server. One verdict per link, in order; a link that
// a cancellation left untested stays Dead. `progress.total` is the caller's; `done` counts the links tested.
std::vector<Verdict> ProbeLinks(const std::vector<std::wstring>& links, UpdateProgress& progress,
                                const std::function<void()>& changed = {});

// `groupNames`: a name is unique within its group only (the list of every country, whose groups are countries).
// `changed` is called from the test threads after each link, and once the lists are read.
UpdateResult Update(const std::vector<Source>& sources, bool groupNames, UpdateProgress& progress,
                    const std::function<void()>& changed = {});

} // namespace maximus_studio::iptv
