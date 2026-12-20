// Lyrics data model for the karaoke feature: the LRC/plain-text parser, the title cleaner that turns a played track
// name into something LRCLIB understands, and the helpers that build LRCLIB requests and pick the best answer.
// Everything here is pure (no I/O besides reading a sidecar file) so it can be called from worker threads; the network
// transfer itself lives in Karaoke.cpp and the drawing in LyricsPainter.cpp.
#pragma once
#include "Network.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::lyrics {

struct Line {
    int ms = -1; // start of the line, -1 for unsynced lyrics
    std::wstring text;
};
struct Lyrics {
    std::vector<Line> lines; // in chronological order if `synced`
    bool synced = false;
    bool instrumental = false;
};
// Reads LRC (several timestamps per line, [offset:] tag; per-word timing is ignored) or plain text.
Lyrics Parse(std::wstring_view text);
// The lyrics kept next to a local file: "<name>.lrc", in any usual encoding (UTF-8, UTF-16, legacy code pages), at most
// 1 MiB. Empty if there is none; read it with Parse.
std::wstring ReadSidecar(const std::filesystem::path& media);
int LineAt(const Lyrics& lyrics, int ms); // last line started at `ms`, -1 before the first line or when not synced

struct Song {
    std::wstring artist, title, album;
    int seconds = 0; // duration, 0 if unknown
};
// Cleans a played title: "Artist - Title (Official Video)" -> artist and title separated.
Song Clean(const Song& song);
std::wstring KeyOf(const Song& song); // normalized artist and title: cache and comparison key
bool SameSong(const Song& a, const Song& b);

// LRCLIB requests (https://lrclib.net/docs).
std::wstring GetUrl(const Song& song);                  // /api/get (artist and title required)
std::wstring SearchUrl(const Song& song, bool freeText); // /api/search: separate fields, or free-text query q=
bool FromRecord(const net::JsonValue& record, Lyrics& out); // false without lyrics or instrumental flag
int Choose(const net::JsonValue& results, const Song& song); // index of the best record, -1 if none is suitable

} // namespace maximus_studio::lyrics
