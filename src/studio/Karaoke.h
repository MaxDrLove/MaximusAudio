#pragma once
// The network is used for a lyrics search (automatic unless the user turned it off, or the "Search lyrics" button): only
// the artist, title, album and duration are sent. With auto-search, the radio being played is also asked for its title.
#include "LyricsLook.h"
#include "Lyrics.h"

#include <string>

namespace maximus_studio::karaoke {

enum class Timing { None, System, Player, Stopwatch }; // lyrics clock
enum class Status { Idle, Searching, Synced, Plain, Instrumental, NotFound, Busy, Failed };

struct Snapshot {
    unsigned revision = 0;      // changes with the lyrics, the status or the detected track
    lyrics::Song song;          // song of the displayed lyrics (cleaned)
    lyrics::Lyrics lyrics;
    Status status = Status::Idle;
    HRESULT error = S_OK;       // Failed
    int retrySeconds = 0;       // Busy
    lyrics::Song media;         // detected track (system or player), even without a search
    Timing mediaSource = Timing::None;
    Timing timing = Timing::None;
    int positionMs = 0;         // position in the track, offset included
    bool playing = false;
    int offsetMs = 0;
    int line = -1;              // current line (synced lyrics)
};

void Start();    // starts the background thread (MTA); no effect if it is already running
void Shutdown(); // stops at program exit (waits at most 2 s for a pending request)
bool Running();
// Copies the state; the lyrics are copied only if `revision` differs from snapshot.revision.
void Read(Snapshot& snapshot);

void Search(const std::wstring& artist, const std::wstring& title);
void Restart();                // stopwatch to 0: lyrics followed without a detected player
void SeekToLine(int line);     // resyncs the clock (stopwatch) or the offset (detected playback) on a line
void SetOffset(int ms);        // -10000..10000 ms, reset to 0 on each new track
inline constexpr int kMaxOffsetMs = 10000;

bool AutoSearch();             // HKCU\Software\MaximusAudio\Karaoke, AutoSearch value (1 by default)
void SetAutoSearch(bool enabled);
bool InVisualizer();           // InVisualizer value (1 by default)
void SetInVisualizer(bool enabled);

// Studio player -> karaoke, about 4 times per second during playback; takes priority over the system controls for 2 s.
// `durationMs` <= 0: live stream, whose title is a station or channel name: no search, unless ReportStream gives the song.
void ReportPlayback(const std::wstring& title, const std::wstring& artist, const std::wstring& album, int positionMs,
                    int durationMs, bool playing);
// Player -> karaoke, together with ReportPlayback while a live audio stream plays (empty `url` otherwise): with auto-search on,
// the service asks the server of this Shoutcast/Icecast radio which song it plays every 15 s, and ReportPlayback then names
// that song. The lyrics start when the title changes, so shift them with the offset if the radio announces it late.
void ReportStream(const std::wstring& url);
// Player -> karaoke, when a local track starts: the lyrics that come with it (the lyrics tag of the file, or the .lrc file next to
// it, as LRC or plain text). They are shown for this song at once, without any search and even with auto-search off, and replace
// the ones found online. Nothing happens if `text` holds no line.
void ProvideLyrics(const std::wstring& artist, const std::wstring& title, const std::wstring& text);
void SetStreamPollMs(int ms);  // tests only: interval between two requests to a radio (at least 100 ms)

// What the visualizer shows of the lyrics at this instant.
struct CaptionView {
    std::wstring previous, current, next; // previous: the line being replaced, drawn only during the entry of the current one
    int ageMs = 0;                        // time since the current line started, -1 during the intro
    int lineMs = 0;                       // time until the next line, 0 after the last one
};
// False if there is nothing to show (option off, no synced lyrics, before the first line, after the last one).
// `sample`: where there are no synced lyrics to show, fills in sample lines instead (preview of the look on the Karaoke page).
bool Caption(CaptionView& caption, bool sample);
// The caption of synced `lyrics` at `positionMs`; false for other lyrics, in the intro more than 5 s before the first line,
// and 10 s after the last one.
bool CaptionAt(const lyrics::Lyrics& lyrics, int positionMs, CaptionView& caption);

// Look of the lyrics in the visualizer (HKCU\Software\MaximusAudio\Karaoke: LyricsTheme, LyricsMotion, LyricsHighlight).
lyricslook::Theme LyricsTheme();
void SetLyricsTheme(lyricslook::Theme theme);
lyricslook::Motion LyricsMotion();
void SetLyricsMotion(lyricslook::Motion motion);
bool LyricsHighlight(); // the sung part of the line takes another color (1 by default)
void SetLyricsHighlight(bool enabled);

} // namespace maximus_studio::karaoke
