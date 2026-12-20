#pragma once
// External subtitles only: tracks embedded in containers (MKV, MP4) are not read, Media Foundation does not expose
// them to the playback engine. Pure functions, except LoadSubtitles.
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::subtitles {

struct Cue {
    double start = 0.0, end = 0.0; // seconds
    std::wstring text;             // lines separated by \n, tags removed
    double reach = 0.0;            // latest end of this cue and the ones before it, set by Parse: it bounds the search of Find
};

// SubRip, WebVTT, SBV, SubViewer 2, ASS/SSA, MicroDVD, SAMI and TTML/DFXP, detected from the content; cues sorted by start.
std::vector<Cue> Parse(std::wstring_view text);
double ParseTimestamp(std::wstring_view text);  // "01:02:03,456", "02:03.456", "1:02:03.45"; -1 if invalid
// Subtitle markup (<i>, <b>, <font ...>, <c.x>, <v Name>, VTT timestamps, {\an8}) and character references (&amp;, &#39;).
// A "<" that does not open one of these tags stays: "I <3 you", "a < b".
std::wstring StripTags(std::wstring_view text);
// UTF-8 or UTF-16 with a byte order mark, UTF-16 without one (NUL bytes between Latin letters), strict UTF-8, else the
// legacy code page that Windows detects in the text (Cyrillic, Greek, Hebrew, Arabic, CJK...), else the ANSI code page.
std::wstring DecodeText(const std::string& bytes);
const Cue* Find(const std::vector<Cue>& cues, double seconds); // latest cue showing at that time (cues sorted by start)
// Everything showing at that time, in start order, one line per line: overlapping cues (typesetting, live captions that
// repeat the previous line) are merged and a line shown by an earlier cue is not repeated. At most kMaxLines lines.
std::wstring TextAt(const std::vector<Cue>& cues, double seconds);
inline constexpr size_t kMaxLines = 6;

bool IsSubtitleFile(const std::filesystem::path& path);
const wchar_t* OpenPatterns(); // "*.srt;*.vtt;..." for the file dialogs
// Files next to a media file ("movie.srt", "movie.fr.srt", "movie.ass"...) and in its "Subs" or "Subtitles" folder; those
// of `language` ("fr", "en") first.
std::vector<std::filesystem::path> FindSidecars(const std::filesystem::path& media, std::wstring_view language);
bool LoadSubtitles(const std::filesystem::path& path, std::vector<Cue>& cues); // at most 8 MB

} // namespace maximus_studio::subtitles
