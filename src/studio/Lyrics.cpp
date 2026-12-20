// Implementation of the lyrics parser, title cleaner and LRCLIB helpers declared in Lyrics.h. The file has three
// parts: string utilities and the multilingual noise lists, the LRC timestamp parsing helpers, then the public API.
#include "Lyrics.h"

#include "UnicodeText.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cwctype>
#include <fstream>

namespace maximus_studio::lyrics {
namespace {

// Base address of the public LRCLIB service; request paths are appended to it.
constexpr wchar_t kApi[] = L"https://lrclib.net/api/";

// Zero-width space (U+200B) is common in scraped titles and is not treated as whitespace by the standard classifier.
bool IsSpace(wchar_t c) { return c == 0x200B || text::IsSpace(c); }

// Trims and collapses every run of whitespace to a single space.
std::wstring Collapse(std::wstring_view value) {
    std::wstring out;
    bool space = false;
    for (const wchar_t c : value) {
        if (IsSpace(c)) {
            space = !out.empty();
            continue;
        }
        if (space) out += L' ';
        space = false;
        out += c;
    }
    return out;
}

// Letters and digits only, accents, case and punctuation removed: accented and plain spellings of a name compare equal.
std::wstring Fold(std::wstring_view value) { return text::FoldKey(value); }

// Splits a title into lowercase word runs; used for whole-word matching so a short noise word never matches inside
// another word (for example hd inside a name).
std::vector<std::wstring> Words(std::wstring_view value) {
    std::vector<std::wstring> words = text::WordRuns(value);
    for (std::wstring& word : words) word = text::Lower(word);
    return words;
}

bool AnyWord(std::wstring_view text, std::initializer_list<std::wstring_view> list) {
    for (const auto& word : Words(text))
        if (std::find(list.begin(), list.end(), word) != list.end()) return true;
    return false;
}

// Mentions added by video platforms and editions, irrelevant to the lyrics. The list is intentionally multilingual
// (English, French, Spanish): it matches third-party titles.
bool IsNoise(std::wstring_view text) {
    return AnyWord(text, {L"official", L"officiel", L"officielle", L"video", L"vidéo", L"audio", L"lyric", L"lyrics", L"paroles",
                          L"letra", L"visualizer", L"visualiser", L"clip", L"hd", L"hq", L"4k", L"remaster", L"remastered",
                          L"remasterisé", L"mv", L"explicit", L"clean", L"karaoke", L"feat", L"ft", L"featuring", L"edit",
                          L"subtitles", L"subtitulado", L"sous", L"color", L"colour"});
}

// Part after a dash that names an edition of the same track ("- Remastered 2011", "- Radio Edit"). Multilingual list too.
bool IsEditionSuffix(std::wstring_view text) {
    return IsNoise(text) || AnyWord(text, {L"radio", L"mono", L"stereo", L"single", L"version", L"live", L"acoustic", L"acoustique",
                                           L"demo", L"bonus", L"original", L"mix", L"edition", L"édition", L"deluxe"});
}

// Removes bracketed groups, but only those whose content is noise: a bracket that is part of the real title is kept.
// Covers round, square, curly and CJK lenticular (U+3010, U+3011) brackets.
std::wstring StripBrackets(std::wstring_view text) {
    static constexpr std::array<std::pair<wchar_t, wchar_t>, 4> kPairs{{{L'(', L')'}, {L'[', L']'}, {L'{', L'}'}, {L'\x3010', L'\x3011'}}};
    std::wstring out(text);
    for (const auto& [open, close] : kPairs) {
        size_t from = 0;
        while ((from = out.find(open, from)) != std::wstring::npos) {
            const size_t to = out.find(close, from + 1);
            if (to == std::wstring::npos) break;
            if (IsNoise(std::wstring_view(out).substr(from + 1, to - from - 1))) out.erase(from, to - from + 1);
            else from = to + 1;
        }
    }
    return Collapse(out);
}

// "Title feat. Guest" -> "Title"; guest credits differ from one platform to another.
std::wstring CutFeat(std::wstring_view text) {
    const std::wstring lower = ToLower(text);
    size_t cut = std::wstring::npos;
    for (const std::wstring_view mark : {L" feat. ", L" feat ", L" ft. ", L" ft ", L" featuring "}) cut = std::min(cut, lower.find(mark));
    return Collapse(cut == std::wstring::npos ? text : text.substr(0, cut));
}

// Drops one pair of matching outer quotes (straight, curly, guillemets or apostrophes), repeatedly.
std::wstring Unquote(std::wstring text) {
    while (text.size() >= 2) {
        const wchar_t a = text.front(), b = text.back();
        if ((a == L'"' && b == L'"') || (a == 0x201C && b == 0x201D) || (a == 0x00AB && b == 0x00BB) || (a == L'\'' && b == L'\''))
            text = Collapse(std::wstring_view(text).substr(1, text.size() - 2));
        else break;
    }
    return text;
}

bool EndsWithNoCase(std::wstring_view text, std::wstring_view end) {
    return text.size() >= end.size() && ToLower(text.substr(text.size() - end.size())) == ToLower(end);
}

// Video channels name themselves after the artist: YouTube auto-generated channels end with a Topic suffix and
// label channels with VEVO. The sizes 8 and 4 are the lengths of those suffixes.
std::wstring ChannelToArtist(std::wstring text) {
    if (EndsWithNoCase(text, L" - Topic")) text.resize(text.size() - 8);
    if (text.size() > 4 && text.ends_with(L"VEVO")) text.resize(text.size() - 4);
    return Collapse(text);
}

// First "artist - title" separator: hyphen, en dash, em dash or tilde surrounded by spaces.
size_t FindDash(std::wstring_view text, size_t& width) {
    size_t best = std::wstring_view::npos;
    for (const std::wstring_view dash : {L" - ", L" \u2013 ", L" \u2014 ", L" ~ "}) {
        const size_t at = text.find(dash);
        if (at < best) {
            best = at;
            width = dash.size();
        }
    }
    return best;
}

// [mm:ss], [mm:ss.x], [mm:ss.xx], [mm:ss.xxx] or [mm:ss:xx] -> milliseconds; -1 if it is not a timestamp.
int ParseStamp(std::wstring_view tag) {
    const size_t colon = tag.find(L':');
    if (colon == std::wstring_view::npos || colon == 0 || colon > 3) return -1;
    int minutes = 0;
    for (size_t i = 0; i < colon; ++i) {
        if (!iswdigit(tag[i])) return -1;
        minutes = minutes * 10 + (tag[i] - L'0');
    }
    std::wstring_view rest = tag.substr(colon + 1);
    if (rest.size() < 2 || !iswdigit(rest[0]) || !iswdigit(rest[1])) return -1;
    const int seconds = (rest[0] - L'0') * 10 + (rest[1] - L'0');
    if (seconds > 59) return -1;
    int fraction = 0;
    if (rest.size() > 2) {
        if (rest[2] != L'.' && rest[2] != L':') return -1;
        const std::wstring_view digits = rest.substr(3);
        if (digits.empty() || digits.size() > 3) return -1;
        for (const wchar_t c : digits) {
            if (!iswdigit(c)) return -1;
            fraction = fraction * 10 + (c - L'0');
        }
        for (size_t i = digits.size(); i < 3; ++i) fraction *= 10;
    }
    return (minutes * 60 + seconds) * 1000 + fraction;
}

// Removes the per-word timing of enhanced LRC: "<00:12.34>word".
std::wstring StripWordStamps(std::wstring_view text) {
    std::wstring out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'<') {
            const size_t close = text.find(L'>', i);
            if (close != std::wstring_view::npos && ParseStamp(text.substr(i + 1, close - i - 1)) >= 0) {
                i = close;
                continue;
            }
        }
        out += text[i];
    }
    return Collapse(out);
}

// The ID tags of the LRC format. Any other "[word: ...]" is a heading of the lyrics ("[Chorus: Rihanna]").
bool IsMetadataTag(std::wstring_view key) {
    static constexpr std::wstring_view known[] = {L"ar", L"ti", L"al", L"au", L"by", L"length", L"offset", L"re", L"ve", L"tool", L"la", L"lr", L"id", L"#"};
    return std::find(std::begin(known), std::end(known), key) != std::end(known);
}

} // namespace

// ---- Public API ----
// Parses either LRC or plain text. LRC rules handled: several leading stamps on one line share the same text, ID tags
// such as ar and ti are hidden, an offset tag (milliseconds) shifts all stamps, and a bracketed heading that is not a
// known tag stays part of the text. If no line has a timestamp, the input is treated as plain lyrics.
Lyrics Parse(std::wstring_view text) {
    Lyrics lyrics;
    std::vector<std::wstring> plain;
    int offset = 0;
    size_t start = 0;
    while (start <= text.size()) {
        // Lines end with LF, CRLF or a lone CR; a CRLF pair is consumed as one break.
        size_t end = text.find_first_of(L"\r\n", start);
        if (end == std::wstring_view::npos) end = text.size();
        std::wstring_view line = text.substr(start, end - start);
        start = end + 1;
        if (end < text.size() && text[end] == L'\r' && start < text.size() && text[start] == L'\n') ++start;

        std::vector<int> stamps;
        bool header = false;
        while (!line.empty() && IsSpace(line.front())) line.remove_prefix(1);
        while (!line.empty() && line.front() == L'[') {
            const size_t close = line.find(L']');
            if (close == std::wstring_view::npos) break;
            const std::wstring_view tag = line.substr(1, close - 1);
            const int ms = ParseStamp(tag);
            if (ms >= 0) stamps.push_back(ms);
            else {
                const size_t colon = tag.find(L':');
                if (colon == std::wstring_view::npos || colon == 0) break; // brackets that belong to the text itself
                const std::wstring key = ToLower(Collapse(tag.substr(0, colon)));
                if (!IsMetadataTag(key)) break;
                if (key == L"offset") {
                    const std::wstring value = Collapse(tag.substr(colon + 1));
                    offset = static_cast<int>(std::clamp(wcstol(value.c_str(), nullptr, 10), -3600000L, 3600000L));
                }
                header = true; // [ar:], [ti:], [al:], [by:], [length:]... tags: not displayed
            }
            line.remove_prefix(close + 1);
            while (!line.empty() && IsSpace(line.front())) line.remove_prefix(1); // "[00:01.00] [00:30.00] text"
        }
        if (!stamps.empty()) {
            const std::wstring words = StripWordStamps(line);
            for (const int ms : stamps) lyrics.lines.push_back({ms, words});
        } else if (!header) {
            plain.push_back(Collapse(line));
        }
        if (end >= text.size()) break;
    }

    if (!lyrics.lines.empty()) {
        // [offset:+500]: the lyrics appear 0.5 s earlier.
        for (auto& line : lyrics.lines) line.ms = std::max(0, line.ms - offset);
        std::stable_sort(lyrics.lines.begin(), lyrics.lines.end(), [](const Line& a, const Line& b) { return a.ms < b.ms; });
        lyrics.synced = true;
        return lyrics;
    }
    // Plain text: consecutive blank lines collapse to one (verse separator), none at either end.
    for (auto& line : plain) {
        if (line.empty() && (lyrics.lines.empty() || lyrics.lines.back().text.empty())) continue;
        lyrics.lines.push_back({-1, std::move(line)});
    }
    while (!lyrics.lines.empty() && lyrics.lines.back().text.empty()) lyrics.lines.pop_back();
    return lyrics;
}

// Binary search for the last line whose start time is not after `ms`. Lines are sorted by Parse, which keeps the
// order of lines sharing a stamp.
int LineAt(const Lyrics& lyrics, int ms) {
    if (!lyrics.synced || lyrics.lines.empty()) return -1;
    const auto after = std::upper_bound(lyrics.lines.begin(), lyrics.lines.end(), ms, [](int t, const Line& line) { return t < line.ms; });
    return static_cast<int>(after - lyrics.lines.begin()) - 1;
}

// The sidecar must be a regular file of 1 byte to 1 MiB (the upper bound protects against a huge file renamed lrc).
// Decoding sniffs the BOM and falls back to legacy code pages, see text::DecodeBytes.
std::wstring ReadSidecar(const std::filesystem::path& media) {
    std::filesystem::path path = media;
    path.replace_extension(L".lrc");
    std::error_code error;
    if (path == media || !std::filesystem::is_regular_file(path, error)) return {};
    const auto size = std::filesystem::file_size(path, error);
    if (error || size == 0 || size > (1u << 20)) return {};
    std::ifstream in(path, std::ios::binary);
    std::string bytes(static_cast<size_t>(size), '\0');
    if (!in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) return {};
    return text::DecodeBytes(bytes);
}

// Heuristic cleanup of titles taken from players and video sites. Order matters: drop the part after a bar, remove
// noise brackets, then decide the role of the two sides of a dash by comparing them with the channel or artist name
// (see the four cases below). Featured guests are cut because LRCLIB indexes the main artist only.
Song Clean(const Song& song) {
    Song out;
    out.album = StripBrackets(Collapse(song.album));
    out.seconds = song.seconds;
    std::wstring artist = Collapse(song.artist);
    std::wstring title = Collapse(song.title);
    if (const size_t bar = title.find(L" | "); bar != std::wstring::npos && bar > 0) title.resize(bar);
    title = StripBrackets(title);

    size_t width = 0;
    const size_t dash = FindDash(title, width);
    if (dash != std::wstring::npos && dash > 0 && dash + width < title.size()) {
        const std::wstring left = Collapse(std::wstring_view(title).substr(0, dash));
        const std::wstring right = Collapse(std::wstring_view(title).substr(dash + width));
        const std::wstring who = Fold(ChannelToArtist(artist)), l = Fold(left), r = Fold(right);
        if (!who.empty() && !r.empty() && r.find(who) != std::wstring::npos && l.find(who) == std::wstring::npos) {
            title = left;                    // "Title - Artist"
        } else if (!who.empty() && !l.empty() && (l.find(who) != std::wstring::npos || who.find(l) != std::wstring::npos)) {
            title = right;                   // "Artist - Title" with the artist known
        } else if (IsEditionSuffix(right)) {
            title = left;                    // "Title - Remastered 2011"
        } else {
            artist = left;                   // video channel: "Artist - Title"
            title = right;
        }
    }
    out.artist = CutFeat(ChannelToArtist(artist));
    out.title = Unquote(CutFeat(StripBrackets(title)));
    if (out.title.empty()) out.title = Collapse(song.title);
    return out;
}

std::wstring KeyOf(const Song& song) { return Fold(song.artist) + L'\n' + Fold(song.title); }

bool SameSong(const Song& a, const Song& b) { return KeyOf(a) == KeyOf(b); }

// Request builders. get is an exact lookup that also uses album and duration (ignored above one hour, which usually
// means a mix or a wrong duration); search is the fuzzy fallback.
std::wstring GetUrl(const Song& song) {
    std::wstring url = std::wstring(kApi) + L"get?artist_name=" + net::UrlEncode(song.artist) + L"&track_name=" + net::UrlEncode(song.title);
    if (!song.album.empty()) url += L"&album_name=" + net::UrlEncode(song.album);
    if (song.seconds > 0 && song.seconds <= 3600) url += L"&duration=" + std::to_wstring(song.seconds);
    return url;
}

std::wstring SearchUrl(const Song& song, bool freeText) {
    if (freeText) {
        const std::wstring query = Collapse(song.artist + L' ' + song.title);
        return std::wstring(kApi) + L"search?q=" + net::UrlEncode(query);
    }
    std::wstring url = std::wstring(kApi) + L"search?track_name=" + net::UrlEncode(song.title);
    if (!song.artist.empty()) url += L"&artist_name=" + net::UrlEncode(song.artist);
    return url;
}

// Prefers synced lyrics, then plain text (forced to unsynced), then the instrumental flag. Returns false when the
// record has nothing displayable.
bool FromRecord(const net::JsonValue& record, Lyrics& out) {
    out = Lyrics{};
    if (record.kind != net::JsonValue::Kind::Object) return false;
    const std::wstring synced = record.String(L"syncedLyrics");
    if (!synced.empty()) {
        out = Parse(synced);
        if (out.synced) return true;
    }
    const std::wstring plain = record.String(L"plainLyrics");
    if (!plain.empty()) {
        out = Parse(plain);
        out.synced = false;
        for (auto& line : out.lines) line.ms = -1;
        if (!out.lines.empty()) return true;
    }
    out = Lyrics{};
    out.instrumental = record.Bool(L"instrumental");
    return out.instrumental;
}

// Scores each search result: title match dominates (exact 100, containment 50 to 70 by length ratio, otherwise the
// record is ignored), then artist match, duration closeness (seconds) and availability of synced lyrics. A result needs
// at least 60 points, so a different song by the same artist is never accepted.
int Choose(const net::JsonValue& results, const Song& song) {
    if (results.kind != net::JsonValue::Kind::Array) return -1;
    const std::wstring title = Fold(song.title), artist = Fold(song.artist);
    if (title.empty()) return -1;
    int best = -1, bestScore = 0;
    for (size_t i = 0; i < results.items.size(); ++i) {
        const auto& record = results.items[i];
        if (record.kind != net::JsonValue::Kind::Object) continue;
        const std::wstring name = Fold(record.String(L"trackName")), who = Fold(record.String(L"artistName"));
        int score = 0;
        const bool inQuery = !name.empty() && name != title && title.find(name) != std::wstring::npos;
        if (name == title) score += 100;
        else if (!name.empty() && (inQuery || name.find(title) != std::wstring::npos)) {
            // The closer the two titles are in length, the better.
            score += 50 + static_cast<int>(20 * std::min(name.size(), title.size()) / std::max(name.size(), title.size()));
        } else continue; // different title: never chosen
        if (!artist.empty()) {
            if (who == artist) score += 60;
            else if (!who.empty() && (who.find(artist) != std::wstring::npos || artist.find(who) != std::wstring::npos)) score += 30;
            else score -= 40;
        } else if (inQuery && name.size() >= 3 && who.size() >= 3 && title.find(who) != std::wstring::npos) {
            score += 60; // free text such as "Daft Punk Get Lucky": the query holds both names
        }
        const double seconds = record.Number(L"duration");
        if (song.seconds > 0 && seconds > 0) {
            const double gap = std::abs(seconds - song.seconds);
            score += gap <= 2 ? 40 : gap <= 5 ? 20 : gap <= 15 ? 0 : -60;
        }
        if (!record.String(L"syncedLyrics").empty()) score += 25;
        else if (!record.String(L"plainLyrics").empty()) score += 10;
        else if (record.Bool(L"instrumental")) score += 5;
        else continue;
        if (score > bestScore) {
            best = static_cast<int>(i);
            bestScore = score;
        }
    }
    return bestScore >= 60 ? best : -1;
}

} // namespace maximus_studio::lyrics
