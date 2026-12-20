// Heuristics that turn a raw video or track title (for example from a web page or a stream) into an artist and a song
// title for display and for the lyrics lookup. Used by the player page and the karaoke code; pure string work with no
// I/O, so it is safe on any thread.
#pragma once

#include <string>
#include <string_view>

namespace maximus_studio::media {

struct TrackTitle {
    std::wstring artist, title;
};
// Splits "Artist - Title" (hyphen or long dash); otherwise the author stands in as artist, minus " - Topic" and "VEVO".
TrackTitle TrackFromTitle(std::wstring_view title, std::wstring_view author);

} // namespace maximus_studio::media
