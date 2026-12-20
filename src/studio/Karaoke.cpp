// The lyrics engine behind the Karaoke page and the lyrics overlay of the visualizer. It detects the song being played
// (the studio player reports it directly, other programs are read from the Windows media session), finds its lyrics
// on lrclib.net, and keeps a clock so the current line can be told at any time. Threading: the UI thread calls the
// public functions at the bottom of this file; one background worker (a WinRT multi-threaded apartment) polls the
// media session once a second, asks radio streams for their title, and runs the HTTP requests. All shared state is the
// Service structure, protected by its lock. The network is never used while holding that lock.
#include "Karaoke.h"
#include "IcyMetadata.h"
#include "MediaMetadata.h"
#include "StudioCore.h"

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace maximus_studio::karaoke {
namespace {

using winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager;
using winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus;

constexpr wchar_t kSettingsKey[] = L"Software\\MaximusAudio\\Karaoke";
constexpr ULONGLONG kPlayerFreshMs = 2000;   // the studio player stays the source while it reports playback
constexpr ULONGLONG kRetryFailedMs = 30000;
constexpr ULONGLONG kManagerRetryMs = 10000; // system media controls unavailable: retry delay
constexpr int kResyncMs = 1000;              // drift tolerated before resyncing the clock to Windows
constexpr size_t kCacheSize = 32;
constexpr size_t kMaxResponse = 2u << 20;
constexpr int kStreamPollMs = 15000; // radio: how often the stream is asked which song it is playing
constexpr int kStreamFailures = 3;   // requests that fail in a row before a stream is left alone

// WinRT TimeSpan (100 ns ticks) to milliseconds, clamped so that odd values from a player cannot overflow an int.
int Ms(winrt::Windows::Foundation::TimeSpan span) {
    return static_cast<int>(std::clamp<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(span).count(), INT_MIN, INT_MAX));
}

// ---- State shared between the UI thread and the worker thread ----

// A playback clock that needs no timer: the position is read by adding the elapsed time to an anchor that is reset on
// every resync, so lyrics can be looked up at any moment from the tick count.
struct Clock { // position = anchor + time elapsed since the resync while playing
    int anchorMs = 0;
    ULONGLONG anchorTick = 0;
    bool playing = false;
    int At(ULONGLONG now) const { return anchorMs + (playing ? static_cast<int>(std::min<ULONGLONG>(now - anchorTick, INT_MAX / 2)) : 0); }
    void Set(int ms, bool play, ULONGLONG now) {
        anchorMs = ms;
        anchorTick = now;
        playing = play;
    }
};

// A detected track from one source (the studio player or the system media session): the raw tags as reported, the
// cleaned song used for searching, its identity key, and the clock that follows its playback.
// seen is the tick of the last report, used to decide whether the source is still alive.
struct Media {
    bool valid = false;
    bool track = false; // the title names a song, not a station or a channel: worth a lyrics search
    std::wstring rawTitle, rawArtist, rawAlbum;
    lyrics::Song song;
    std::wstring key;
    Clock clock;
    int durationMs = 0;
    int lastReported = -1;
    ULONGLONG seen = 0;
};

// A finished search kept in memory (the cache is at most kCacheSize entries) so replaying a song does not hit the network.
struct Cached {
    std::wstring key;
    lyrics::Song song;
    lyrics::Lyrics lyrics;
    Status status = Status::NotFound;
};

// Outcome of a network search. retryAfter is in seconds and is only set for the Busy status.
struct Result {
    Status status = Status::NotFound;
    lyrics::Lyrics lyrics;
    HRESULT error = S_OK;
    DWORD retryAfter = 0;
};

// Live audio stream (radio) of the player: its server announces the song being played.
struct Stream {
    std::wstring url, title;
    ULONGLONG seen = 0;    // last report of the player
    ULONGLONG polled = 0;  // last request to the server
    ULONGLONG ok = 0;      // last answer
    ULONGLONG changed = 0; // estimated start of `title`
    int failures = 0;
    bool unsupported = false; // the server sends no titles: left alone
};

// The whole module state. Everything except the atomics is protected by lock. The atomics hold settings that are read
// from the registry once (-1 means not read yet) and may be asked often from the paint code without taking the lock.
// revision increases whenever the lyrics, the status or the detected track change, so a reader can tell whether it
// has to copy the lyrics again. busyUntil is the tick before which no request is made after the server asked to wait.
struct Service {
    std::mutex lock;
    std::thread worker;
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<bool> stop{false}, running{false};
    std::atomic<int> inVisualizer{-1}, lyricsTheme{-1}, lyricsMotion{-1}, lyricsHighlight{-1}, streamPollMs{kStreamPollMs};
    unsigned revision = 1;

    lyrics::Song song;
    std::wstring songKey;
    lyrics::Lyrics lyrics;
    Status status = Status::Idle;
    HRESULT error = S_OK;
    ULONGLONG busyUntil = 0;

    Media system, player;
    Stream stream;
    std::wstring mediaKey;
    Clock stopwatch;
    bool forceStopwatch = false;
    int offset = 0;

    bool manualPending = false;
    lyrics::Song manual;
    std::wstring autoKey; // last detected track handled by the automatic search
    ULONGLONG autoTick = 0;
    std::vector<Cached> cache; // most recent last
};

// Never freed: the background thread may finish a request after Shutdown (program exit).
Service& S() {
    static Service* service = new Service;
    return *service;
}

// DWORD settings below HKCU kSettingsKey; a missing value or another type gives the fallback.
DWORD ReadFlag(const wchar_t* name, DWORD fallback) {
    DWORD value = fallback, size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS) value = fallback;
    return value;
}

void WriteFlag(const wchar_t* name, DWORD value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, name, REG_DWORD, &value, sizeof(value));
}

// A choice 0..count-1 read once from the registry; a stored value out of range gives the default.
int StoredChoice(std::atomic<int>& cache, const wchar_t* name, int fallback, int count) {
    int value = cache;
    if (value < 0) {
        const DWORD stored = ReadFlag(name, static_cast<DWORD>(fallback));
        cache = value = stored < static_cast<DWORD>(count) ? static_cast<int>(stored) : fallback;
    }
    return value;
}

// Sample captions for the look preview of the Karaoke page. The line is chosen from the tick count (3.2 s each, three
// lines in turn), so the preview animates like real lyrics without needing any state.
bool SampleCaption(CaptionView& out) {
    constexpr int kSampleLineMs = 3200, kSampleLines = 3;
    const wchar_t* const lines[kSampleLines] = {Tr(L"Sing along with Maximus Audio"), Tr(L"Pick a theme and an animation"),
                                                 Tr(L"Your lyrics will look like this")};
    const int phase = static_cast<int>(GetTickCount64() % (static_cast<ULONGLONG>(kSampleLineMs) * kSampleLines));
    const int index = phase / kSampleLineMs;
    out = {};
    out.previous = lines[(index + kSampleLines - 1) % kSampleLines];
    out.current = lines[index];
    out.next = lines[(index + 1) % kSampleLines];
    out.ageMs = phase % kSampleLineMs;
    out.lineMs = kSampleLineMs;
    return true;
}

// Which source describes the track now: the studio player while it keeps reporting (it is more precise than the
// system session and has priority), else the system media session, else none.
const Media* ActiveMedia(const Service& s, ULONGLONG now) {
    if (s.player.valid && now - s.player.seen < kPlayerFreshMs) return &s.player;
    if (s.system.valid) return &s.system;
    return nullptr;
}

// Which clock drives the lyrics: the detected source only when the displayed lyrics are for that same track,
// otherwise a stopwatch started by hand (or by showing the lyrics). None without lyrics.
Timing TimingOf(const Service& s, const Media* media) {
    if (s.forceStopwatch) return Timing::Stopwatch;
    if (media && !s.songKey.empty() && media->key == s.songKey) return media == &s.player ? Timing::Player : Timing::System;
    return s.songKey.empty() ? Timing::None : Timing::Stopwatch;
}

// Position in the song in ms used to find the lyrics line: the clock of the chosen source plus the user offset.
// A positive offset therefore shows the lyrics earlier.
int PositionOf(const Service& s, Timing timing, const Media* media, ULONGLONG now) {
    switch (timing) {
    case Timing::System:
    case Timing::Player: return media->clock.At(now) + s.offset;
    case Timing::Stopwatch: return s.stopwatch.At(now) + s.offset;
    default: return 0;
    }
}

// Call with the lock held after every system or player update.
void MediaChanged(Service& s, ULONGLONG now) {
    const Media* media = ActiveMedia(s, now);
    const std::wstring key = media ? media->key : std::wstring();
    if (key == s.mediaKey) return;
    s.mediaKey = key;
    s.offset = 0;
    s.forceStopwatch = false;
    ++s.revision;
    SetEvent(s.wake);
}

// Stores a report of one source. The cleaned song and key are recomputed only when a tag really changed. The key stays
// empty when there is no title, which also marks the source as not valid.
void UpdateMedia(Media& media, const std::wstring& title, const std::wstring& artist, const std::wstring& album, int durationMs, bool track) {
    if (title != media.rawTitle || artist != media.rawArtist || album != media.rawAlbum || durationMs != media.durationMs || track != media.track) {
        media.rawTitle = title;
        media.rawArtist = artist;
        media.rawAlbum = album;
        media.track = track;
        const int seconds = durationMs > 0 ? (durationMs + 500) / 1000 : 0;
        // A station or channel name is kept as is: it is not a song.
        media.song = track ? lyrics::Clean({artist, title, album, seconds}) : lyrics::Song{artist, title, album, 0};
        media.key = title.empty() ? std::wstring() : lyrics::KeyOf(media.song);
    }
    media.durationMs = durationMs;
    media.valid = !title.empty();
}

// A radio only counts while the player keeps reporting it (the same freshness as the player itself).
bool StreamActive(const Stream& stream, ULONGLONG now) { return !stream.url.empty() && now - stream.seen < kPlayerFreshMs; }

// One poll of the Windows media session (worker thread, about once a second). The WinRT calls are made without the lock,
// then the result is published under it. If the session manager cannot be created or fails, it is dropped and only
// retried after kManagerRetryMs.
void PollSystem(GlobalSystemMediaTransportControlsSessionManager& manager, ULONGLONG& retry) {
    Service& s = S();
    const ULONGLONG now = GetTickCount64();
    bool found = false;
    std::wstring title, artist, album;
    int durationMs = 0, reported = 0, predicted = 0;
    bool playing = false, stamped = false;
    try {
        if (!manager) {
            if (now < retry) return;
            manager = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
        }
        if (const auto session = manager.GetCurrentSession()) {
            const auto properties = session.TryGetMediaPropertiesAsync().get();
            const auto timeline = session.GetTimelineProperties();
            const auto playback = session.GetPlaybackInfo();
            title = properties.Title().c_str();
            artist = properties.Artist().c_str();
            if (artist.empty()) artist = properties.AlbumArtist().c_str();
            album = properties.AlbumTitle().c_str();
            durationMs = std::max(0, Ms(timeline.EndTime() - timeline.StartTime()));
            reported = std::max(0, Ms(timeline.Position() - timeline.StartTime()));
            playing = playback.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
            // Timestamped position: extrapolated to now while playing.
            const auto updated = timeline.LastUpdatedTime();
            stamped = updated.time_since_epoch().count() != 0;
            predicted = reported;
            if (stamped && playing) predicted += std::max(0, Ms(winrt::clock::now() - updated));
            if (durationMs > 0) predicted = std::min(predicted, durationMs);
            found = !title.empty();
        }
    } catch (const winrt::hresult_error&) {
        manager = nullptr;
        retry = now + kManagerRetryMs;
    }

    std::lock_guard guard(s.lock);
    Media& media = s.system;
    if (!found) {
        if (media.valid) {
            media = Media{};
            MediaChanged(s, now);
        }
        return;
    }
    const std::wstring before = media.key;
    const bool wasPlaying = media.clock.playing, wasValid = media.valid;
    UpdateMedia(media, title, artist, album, durationMs, durationMs > 0 || !artist.empty()); // a player without timeline (radio) still names the song
    // Resync the local clock for a new track or a play or pause change. Otherwise, follow Windows only when it drifts by
    // more than kResyncMs (timestamped position) or when an untimestamped player reports a different position.
    if (!wasValid || media.key != before || playing != wasPlaying) media.clock.Set(predicted, playing, now);
    else if (stamped ? std::abs(predicted - media.clock.At(now)) > kResyncMs : reported != media.lastReported)
        media.clock.Set(stamped ? predicted : reported, playing, now);
    media.lastReported = reported;
    media.seen = now;
    MediaChanged(s, now);
}

// ---- Lyrics service requests (worker thread) ----

// GET JSON: 200 (json filled), 404, or -1 (failure result filled).
int GetJson(const std::wstring& url, net::JsonValue& json, Result& result) {
    net::HttpResult http;
    const HRESULT hr = net::HttpGet(url, http, kMaxResponse);
    if (FAILED(hr)) {
        result.status = Status::Failed;
        result.error = hr;
        return -1;
    }
    // Too many requests (429) or service unavailable (503): not a failure, the Retry-After delay is honoured (30 s default).
    if (http.status == 429 || http.status == 503) {
        result.status = Status::Busy;
        result.retryAfter = http.retryAfter ? http.retryAfter : 30;
        return -1;
    }
    if (http.status == 404) return 404;
    if (http.status != 200) {
        result.status = Status::Failed;
        result.error = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_HTTP, http.status);
        return -1;
    }
    if (!net::ParseJson(http.body, json)) {
        result.status = Status::Failed;
        result.error = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        return -1;
    }
    return 200;
}

// Reads the lyrics of one record: the status is Synced (timestamped lines), Plain (text only) or Instrumental (a record
// without lines). False when the record holds nothing usable, so the caller goes on with the next search.
bool Accept(const net::JsonValue& record, Result& result) {
    if (!lyrics::FromRecord(record, result.lyrics)) return false;
    result.status = result.lyrics.synced ? Status::Synced : result.lyrics.lines.empty() ? Status::Instrumental : Status::Plain;
    return true;
}

// Sequential requests, never in parallel: exact signature, then search by fields, then free-text search.
Result Fetch(const lyrics::Song& song) {
    Result result;
    net::JsonValue json;
    if (!song.artist.empty()) {
        const int code = GetJson(lyrics::GetUrl(song), json, result);
        if (code < 0 || (code == 200 && Accept(json, result))) return result;
    }
    for (const bool freeText : {false, true}) {
        if (S().stop) break;
        const int code = GetJson(lyrics::SearchUrl(song, freeText), json, result);
        if (code < 0) return result;
        if (code != 200) continue;
        int best = lyrics::Choose(json, song);
        // "Title - Artist": the order of a video or radio title is a guess, so these results are also read the other way round.
        if (best < 0 && freeText && !song.artist.empty()) best = lyrics::Choose(json, {song.title, song.artist, song.album, song.seconds});
        if (best >= 0 && Accept(json.items[static_cast<size_t>(best)], result)) return result;
    }
    result = Result{};
    return result;
}

// Publishes a song and its lyrics as the displayed state and bumps the revision so readers refresh (call with the
// lock held). The stopwatch restarts at zero when the lyrics do not belong to the detected playback.
void Show(Service& s, const lyrics::Song& song, const std::wstring& key, const lyrics::Lyrics& words, Status status, ULONGLONG now) {
    s.song = song;
    s.songKey = key;
    s.lyrics = words;
    s.status = status;
    s.error = S_OK;
    if (key != s.mediaKey) s.stopwatch.Set(0, true, now); // lyrics without detected playback: stopwatch at 0
    s.forceStopwatch = false;
    ++s.revision;
}

// Shows the lyrics of a song: from the memory cache if possible (the entry becomes the most recent one), or from the
// network. The state is first set to Searching (or Busy when the server asked us to wait), then the request runs without
// the lock, and the answer is published only if the program is not shutting down. Busy and Failed answers are not cached.
void Lookup(const lyrics::Song& requested) {
    Service& s = S();
    const lyrics::Song song = lyrics::Clean(requested);
    const std::wstring key = lyrics::KeyOf(song);
    {
        std::lock_guard guard(s.lock);
        const ULONGLONG now = GetTickCount64();
        const auto cached = std::find_if(s.cache.begin(), s.cache.end(), [&](const Cached& c) { return c.key == key; });
        if (cached != s.cache.end()) {
            Cached entry = *cached;
            s.cache.erase(cached);
            s.cache.push_back(entry);
            Show(s, entry.song, key, entry.lyrics, entry.status, now);
            return;
        }
        if (now < s.busyUntil) {
            Show(s, song, key, {}, Status::Busy, now);
            return;
        }
        Show(s, song, key, {}, Status::Searching, now);
    }
    Result result = Fetch(song);
    if (s.stop) return;
    std::lock_guard guard(s.lock);
    const ULONGLONG now = GetTickCount64();
    // The extra time below one second spreads out the retries after a busy answer.
    if (result.status == Status::Busy) s.busyUntil = now + result.retryAfter * 1000ull + GetTickCount64() % 1000;
    Show(s, song, key, result.lyrics, result.status, now);
    s.error = result.error;
    if (result.status != Status::Busy && result.status != Status::Failed) {
        if (s.cache.size() >= kCacheSize) s.cache.erase(s.cache.begin());
        s.cache.push_back({key, song, std::move(result.lyrics), result.status});
    }
}

// Asks the radio the player is tuned to which song it is playing, every streamPollMs; ReportPlayback reads the answer.
// Only while auto-search is on: it is the same permission as the lyrics search it feeds.
void PollStream() {
    Service& s = S();
    if (!AutoSearch()) return;
    std::wstring url;
    {
        std::lock_guard guard(s.lock);
        const ULONGLONG now = GetTickCount64();
        Stream& stream = s.stream;
        if (!StreamActive(stream, now) || stream.unsupported || (stream.polled && now - stream.polled < static_cast<ULONGLONG>(s.streamPollMs.load())))
            return;
        stream.polled = now;
        url = stream.url;
    }
    net::HttpResult http;
    // The request asks the server for in-stream titles and reads only up to the first metadata block of the stream.
    const HRESULT hr = net::HttpSend({.url = url, .headers = L"Icy-MetaData: 1\r\n", .redirects = true, .mediaRead = net::HttpRequest::MediaRead::Icy}, http);
    if (s.stop) return;
    std::lock_guard guard(s.lock);
    Stream& stream = s.stream;
    if (stream.url != url) return; // another station since the request
    const ULONGLONG now = GetTickCount64();
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)) {
        stream.unsupported = true;
        return;
    }
    if (FAILED(hr) || http.status < 200 || http.status >= 300) {
        if (++stream.failures >= kStreamFailures) stream.unsupported = true;
        return;
    }
    stream.failures = 0;
    const std::wstring title = net::IcyTitle(http.body);
    if (title != stream.title) {
        stream.title = title;
        // The song started somewhere between the last answer and this one; a first answer says nothing of when it started.
        stream.changed = stream.ok ? stream.ok + (now - stream.ok) / 2 : now;
    }
    stream.ok = now;
}

// Body of the worker thread. Every loop turn waits at most one second (or until SetEvent wakes it), polls the media
// session and the radio, then decides whether a lyrics search is due: a manual request wins over the automatic one.
// WinRT needs the thread to join a multi-threaded apartment, and every WinRT object must be released before it ends,
// hence the extra scope around the session manager.
void Work() {
    Service& s = S();
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    {
        GlobalSystemMediaTransportControlsSessionManager manager{nullptr};
        ULONGLONG retry = 0;
        while (!s.stop) {
            WaitForSingleObject(s.wake, 1000);
            if (s.stop) break;
            PollSystem(manager, retry);
            PollStream();
            lyrics::Song target;
            bool search = false;
            {
                std::lock_guard guard(s.lock);
                const ULONGLONG now = GetTickCount64();
                if (s.manualPending) {
                    target = s.manual;
                    s.manualPending = false;
                    search = true;
                } else if (const Media* media = ActiveMedia(s, now); media && media->track && AutoSearch()) {
                    // Search a detected track once. A failed search is tried again after kRetryFailedMs, and a busy one as
                    // soon as the server delay is over; both only while the track is still the one shown.
                    const bool retryFailed = media->key == s.autoKey && s.songKey == s.autoKey && now >= s.busyUntil &&
                                             ((s.status == Status::Failed && now - s.autoTick > kRetryFailedMs) || s.status == Status::Busy);
                    if (media->key != s.autoKey || retryFailed) {
                        target = media->song;
                        s.autoKey = media->key;
                        s.autoTick = now;
                        search = true;
                    }
                }
            }
            if (search && !target.title.empty()) Lookup(target);
        }
    }
    winrt::uninit_apartment();
}

} // namespace

// ---- Public interface (called from the UI thread and the player) ----

// Starts the worker once; safe to call again.
void Start() {
    Service& s = S();
    if (s.running.exchange(true)) return;
    s.stop = false;
    s.worker = std::thread(Work);
}

// Stops the worker at program exit. It waits at most two seconds: a request blocked in the network layer is simply
// abandoned (the service object is never freed, so the late thread stays safe).
void Shutdown() {
    Service& s = S();
    if (!s.running.exchange(false)) return;
    s.stop = true;
    SetEvent(s.wake);
    if (WaitForSingleObject(s.worker.native_handle(), 2000) == WAIT_OBJECT_0) s.worker.join();
    else s.worker.detach(); // blocked request: the process exits without waiting for it
}

bool Running() { return S().running; }

// Copies the state for the UI. The lyrics (the large part) are copied only when the revision moved; the clock related
// fields are recomputed on every call because they change continuously.
void Read(Snapshot& snapshot) {
    Service& s = S();
    std::lock_guard guard(s.lock);
    const ULONGLONG now = GetTickCount64();
    const Media* media = ActiveMedia(s, now);
    if (snapshot.revision != s.revision) {
        snapshot.revision = s.revision;
        snapshot.song = s.song;
        snapshot.lyrics = s.lyrics;
        snapshot.status = s.status;
        snapshot.error = s.error;
        snapshot.media = media ? media->song : lyrics::Song{};
        snapshot.mediaSource = media == &s.player ? Timing::Player : media ? Timing::System : Timing::None;
    }
    snapshot.retrySeconds = now < s.busyUntil ? static_cast<int>((s.busyUntil - now + 999) / 1000) : 0;
    snapshot.timing = TimingOf(s, media);
    snapshot.positionMs = PositionOf(s, snapshot.timing, media, now);
    snapshot.playing = snapshot.timing == Timing::Stopwatch || (media && media->clock.playing);
    snapshot.offsetMs = s.offset;
    snapshot.line = lyrics::LineAt(s.lyrics, snapshot.positionMs);
}

// Queues a manual search for the worker. If the typed song is the one being played, the duration and album of the
// detected track refine the request.
void Search(const std::wstring& artist, const std::wstring& title) {
    Service& s = S();
    Start();
    std::lock_guard guard(s.lock);
    s.manual = lyrics::Song{artist, title, {}, 0};
    // Same track as the detected playback: its duration and album refine the search.
    if (const Media* media = ActiveMedia(s, GetTickCount64()); media && lyrics::SameSong(lyrics::Clean(s.manual), media->song)) {
        s.manual.album = media->song.album;
        s.manual.seconds = media->song.seconds;
    }
    s.manualPending = true;
    SetEvent(s.wake);
}

void Restart() {
    Service& s = S();
    std::lock_guard guard(s.lock);
    s.forceStopwatch = true;
    s.offset = 0;
    s.stopwatch.Set(0, true, GetTickCount64());
}

// Makes the given line the current one now. With a detected playback it moves the offset, as long as it stays within
// plus or minus kMaxOffsetMs; beyond that, it falls back to the stopwatch started on that line.
void SeekToLine(int line) {
    Service& s = S();
    std::lock_guard guard(s.lock);
    if (!s.lyrics.synced || line < 0 || line >= static_cast<int>(s.lyrics.lines.size())) return;
    const ULONGLONG now = GetTickCount64();
    const int target = s.lyrics.lines[static_cast<size_t>(line)].ms;
    const Media* media = ActiveMedia(s, now);
    const Timing timing = TimingOf(s, media);
    if (timing == Timing::System || timing == Timing::Player) {
        const int needed = target - media->clock.At(now);
        if (std::abs(needed) <= kMaxOffsetMs) {
            s.offset = needed;
            return;
        }
        s.forceStopwatch = true; // offset too large: fall back to the stopwatch
    }
    s.offset = 0;
    s.stopwatch.Set(target, true, now);
}

void SetOffset(int ms) {
    Service& s = S();
    std::lock_guard guard(s.lock);
    s.offset = std::clamp(ms, -kMaxOffsetMs, kMaxOffsetMs);
}

bool AutoSearch() { return ReadFlag(L"AutoSearch", 1) != 0; }

void SetAutoSearch(bool enabled) {
    WriteFlag(L"AutoSearch", enabled ? 1 : 0);
    if (enabled) {
        Start();
        std::lock_guard guard(S().lock);
        S().autoKey.clear(); // also search the track that is already playing
        SetEvent(S().wake);
    }
}

bool InVisualizer() {
    Service& s = S();
    int value = s.inVisualizer;
    if (value < 0) s.inVisualizer = value = ReadFlag(L"InVisualizer", 1) != 0;
    return value != 0;
}

void SetInVisualizer(bool enabled) {
    WriteFlag(L"InVisualizer", enabled ? 1 : 0);
    S().inVisualizer = enabled ? 1 : 0;
}

// Called by the player several times a second. For a live radio, the title the server announced (see PollStream)
// replaces the station name, and the clock restarts at the estimated start of that song.
void ReportPlayback(const std::wstring& title, const std::wstring& artist, const std::wstring& album, int positionMs, int durationMs,
                    bool playing) {
    Service& s = S();
    std::lock_guard guard(s.lock);
    const ULONGLONG now = GetTickCount64();
    const Stream& stream = s.stream;
    if (durationMs <= 0 && StreamActive(stream, now) && !stream.title.empty()) {
        // Radio: the song its server announces replaces the station name, and its clock starts with it.
        const media::TrackTitle song = media::TrackFromTitle(stream.title, {});
        UpdateMedia(s.player, song.title, song.artist, {}, 0, true);
        positionMs = static_cast<int>(std::min<ULONGLONG>(now - stream.changed, INT_MAX / 2));
    } else {
        UpdateMedia(s.player, title, artist, album, durationMs, durationMs > 0);
    }
    s.player.clock.Set(std::max(0, positionMs), playing, now);
    s.player.seen = now;
    MediaChanged(s, now);
}

// Called by the player while a live radio plays. A new address starts a new Stream record; the same address only
// renews the last-seen time.
void ReportStream(const std::wstring& url) {
    Service& s = S();
    std::lock_guard guard(s.lock);
    if (url != s.stream.url) s.stream = Stream{url};
    s.stream.seen = GetTickCount64();
}

// Lyrics that came with a local file are put in the cache (replacing an online result for the same track) and shown
// at once. autoKey is set to the track so the automatic search does not replace them with an online result.
void ProvideLyrics(const std::wstring& artist, const std::wstring& title, const std::wstring& text) {
    const lyrics::Song song = lyrics::Clean({artist, title, {}, 0});
    const std::wstring key = lyrics::KeyOf(song);
    lyrics::Lyrics words = lyrics::Parse(text);
    if (title.empty() || words.lines.empty()) return;
    const Status status = words.synced ? Status::Synced : Status::Plain;
    Service& s = S();
    std::lock_guard guard(s.lock);
    std::erase_if(s.cache, [&](const Cached& cached) { return cached.key == key; });
    if (s.cache.size() >= kCacheSize) s.cache.erase(s.cache.begin());
    s.cache.push_back({key, song, words, status});
    s.autoKey = key; // this track is not searched
    Show(s, song, key, words, status, GetTickCount64());
}

void SetStreamPollMs(int ms) { S().streamPollMs = std::max(100, ms); }

// ---- Caption for the visualizer ----

// Builds the previous, current and next line for a playback position. An empty line of synced lyrics (a musical pause)
// shows as a music note. Before the first line the intro is announced only during the last 5 s before it, and the
// last line is dropped 10 s after it started, so a track end does not keep a stale line on screen.
bool CaptionAt(const lyrics::Lyrics& lyrics, int position, CaptionView& out) {
    out = {};
    if (!lyrics.synced || lyrics.lines.empty()) return false;
    const auto& lines = lyrics.lines;
    const int index = lyrics::LineAt(lyrics, position);
    const auto text = [](const std::wstring& line) { return line.empty() ? std::wstring(L"\u266A") : line; };
    if (index < 0) {
        if (lines.front().ms - position > 5000) return false; // intro: the first line is announced 5 s ahead
        out.current = L"\u266A";
        out.next = text(lines.front().text);
        out.ageMs = -1;
        out.lineMs = lines.front().ms - position;
        return true;
    }
    const size_t at = static_cast<size_t>(index);
    if (at + 1 == lines.size() && position - lines.back().ms > 10000) return false; // end of the track
    if (at > 0) out.previous = text(lines[at - 1].text);
    out.current = text(lines[at].text);
    if (at + 1 < lines.size()) out.next = text(lines[at + 1].text);
    out.ageMs = position - lines[at].ms;
    out.lineMs = at + 1 < lines.size() ? lines[at + 1].ms - lines[at].ms : 0;
    return true;
}

// The caption the visualizer draws now. Without usable synced lyrics it can fall back to the sample lines, but only
// when the caller asks for a preview.
bool Caption(CaptionView& out, bool sample) {
    Service& s = S();
    out = {};
    if (s.running && InVisualizer()) {
        std::lock_guard guard(s.lock);
        if (s.lyrics.synced && !s.lyrics.lines.empty()) {
            const ULONGLONG now = GetTickCount64();
            const Media* media = ActiveMedia(s, now);
            return CaptionAt(s.lyrics, PositionOf(s, TimingOf(s, media), media, now), out);
        }
    }
    return sample && SampleCaption(out);
}

// ---- Look of the lyrics (saved in the registry) ----

lyricslook::Theme LyricsTheme() {
    return static_cast<lyricslook::Theme>(StoredChoice(S().lyricsTheme, L"LyricsTheme", static_cast<int>(lyricslook::kDefaultTheme),
                                                       lyricslook::kThemeCount));
}

void SetLyricsTheme(lyricslook::Theme theme) {
    const int value = static_cast<int>(theme);
    if (value < 0 || value >= lyricslook::kThemeCount) return;
    WriteFlag(L"LyricsTheme", static_cast<DWORD>(value));
    S().lyricsTheme = value;
}

lyricslook::Motion LyricsMotion() {
    return static_cast<lyricslook::Motion>(StoredChoice(S().lyricsMotion, L"LyricsMotion", static_cast<int>(lyricslook::kDefaultMotion),
                                                        lyricslook::kMotionCount));
}

void SetLyricsMotion(lyricslook::Motion motion) {
    const int value = static_cast<int>(motion);
    if (value < 0 || value >= lyricslook::kMotionCount) return;
    WriteFlag(L"LyricsMotion", static_cast<DWORD>(value));
    S().lyricsMotion = value;
}

bool LyricsHighlight() { return StoredChoice(S().lyricsHighlight, L"LyricsHighlight", 1, 2) != 0; }

void SetLyricsHighlight(bool enabled) {
    WriteFlag(L"LyricsHighlight", enabled ? 1 : 0);
    S().lyricsHighlight = enabled ? 1 : 0;
}

} // namespace maximus_studio::karaoke
