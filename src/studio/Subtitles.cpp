#include "Subtitles.h"

#include "UnicodeText.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <map>
#include <system_error>

namespace maximus_studio::subtitles {
namespace {

constexpr size_t kMaxCues = 100000;
constexpr size_t kLookBack = 4096;       // cues that Find and TextAt examine before the one that started last
constexpr double kDefaultFps = 23.976;   // MicroDVD counts frames; most films run at this rate unless the file says otherwise
constexpr double kSloppyOverlap = 0.25;  // a cue that the next one overlaps by less than this ended where the next one starts
constexpr std::wstring_view kExtensions[] = {L".srt", L".vtt", L".ass", L".ssa", L".sub", L".sbv", L".smi", L".sami", L".ttml", L".dfxp"};

bool IsBlank(wchar_t c) { return text::IsSpace(c) || c == 0xFEFF; }

std::wstring_view Trim(std::wstring_view text) {
    while (!text.empty() && IsBlank(text.front())) text.remove_prefix(1);
    while (!text.empty() && IsBlank(text.back())) text.remove_suffix(1);
    return text;
}

std::wstring Lower(std::wstring text) {
    for (auto& c : text) c = static_cast<wchar_t>(towlower(c));
    return text;
}

// ASCII-only lowercase: the length never changes, so a position found in the copy holds in the original.
std::wstring AsciiLower(std::wstring_view text) {
    std::wstring out(text);
    for (wchar_t& c : out)
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
    return out;
}

bool StartsNoCase(std::wstring_view text, std::wstring_view lowerPrefix) {
    return text.size() >= lowerPrefix.size() && AsciiLower(text.substr(0, lowerPrefix.size())) == lowerPrefix;
}

bool IsDigits(std::wstring_view text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

bool IsAsciiLetterOrDigit(wchar_t c) { return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9'); }

// LF, CRLF and the CR alone of old Mac files all end a line.
std::vector<std::wstring_view> SplitLines(std::wstring_view text) {
    std::vector<std::wstring_view> lines;
    for (size_t start = 0; start <= text.size();) {
        size_t end = text.find_first_of(L"\r\n", start);
        if (end == std::wstring_view::npos) end = text.size();
        lines.push_back(text.substr(start, end - start));
        if (end >= text.size()) break;
        start = end + 1;
        if (text[end] == L'\r' && start < text.size() && text[start] == L'\n') ++start;
    }
    return lines;
}

// Adds the lines of `cleaned` (markup already removed) to a cue text: trimmed, empty lines dropped.
void AppendText(std::wstring& target, std::wstring_view cleaned) {
    for (const std::wstring_view raw : SplitLines(cleaned)) {
        const std::wstring_view line = Trim(raw);
        if (line.empty()) continue;
        if (!target.empty()) target += L'\n';
        target += line;
    }
}

// Character references of subtitle text: &lrm; and &rlm; (invisible marks) go, &nbsp; is a plain space, the rest as in HTML.
std::wstring Entities(std::wstring_view text) {
    if (text.find(L'&') == std::wstring_view::npos) return std::wstring(text);
    std::wstring prepared;
    prepared.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'&') {
            if (text.compare(i, 5, L"&lrm;") == 0 || text.compare(i, 5, L"&rlm;") == 0) {
                i += 4;
                continue;
            }
            if (text.compare(i, 6, L"&nbsp;") == 0) {
                prepared += L' ';
                i += 5;
                continue;
            }
        }
        prepared += text[i];
    }
    return text::DecodeEntities(prepared, true);
}

// Names of the tags that subtitle files use: SubRip and WebVTT markup and a little HTML.
bool IsKnownTag(std::wstring_view name) {
    static constexpr std::wstring_view known[] = {L"b",   L"i",   L"u",    L"s",     L"c",    L"v",     L"a",      L"p",      L"q",     L"em",
                                                  L"br",  L"tt",  L"rt",   L"rp",    L"hr",   L"div",   L"sub",    L"sup",    L"del",   L"ins",
                                                  L"pre", L"big", L"font", L"lang",  L"span", L"ruby",  L"code",   L"mark",   L"small", L"strong",
                                                  L"strike", L"center"};
    return std::find(std::begin(known), std::end(known), name) != std::end(known);
}

// Search for a terminator that remembers its failure: if there is none from a position on, there is none from any later
// one, so a text full of unterminated openers is still read in linear time.
struct Seek {
    std::wstring_view text, needle;
    size_t failedFrom = std::wstring_view::npos;
    size_t operator()(size_t from) {
        if (from >= failedFrom) return std::wstring_view::npos;
        const size_t at = text.find(needle, from);
        if (at == std::wstring_view::npos) failedFrom = from;
        return at;
    }
};

// Length of the subtitle tag that starts at text[i] == '<'; 0 if it is not one. `lineBreak` tells <br>.
size_t TagLength(std::wstring_view text, size_t i, bool& lineBreak, Seek& angle) {
    lineBreak = false;
    size_t at = i + 1;
    if (at >= text.size()) return 0;
    const bool closing = text[at] == L'/';
    if (closing) ++at;
    if (!closing && text[at] >= L'0' && text[at] <= L'9') { // WebVTT karaoke timestamp: <00:01:02.500>
        size_t k = at;
        while (k < text.size() && k - at < 16 && ((text[k] >= L'0' && text[k] <= L'9') || text[k] == L':' || text[k] == L'.' || text[k] == L',')) ++k;
        return k < text.size() && text[k] == L'>' && text.substr(at, k - at).find(L':') != std::wstring_view::npos ? k - i + 1 : 0;
    }
    const size_t nameStart = at;
    while (at < text.size() && IsAsciiLetterOrDigit(text[at])) ++at;
    if (at == nameStart || at - nameStart > 8) return 0;
    const std::wstring name = AsciiLower(text.substr(nameStart, at - nameStart));
    if (!IsKnownTag(name)) return 0;
    if (at < text.size() && text[at] != L'>' && text[at] != L'/' && text[at] != L'.' && text[at] != L' ' && text[at] != L'\t') return 0;
    const size_t close = angle(at);
    if (close == std::wstring_view::npos) return 0;
    lineBreak = name == L"br";
    return close - i + 1;
}

// Length of the comment, declaration or processing instruction that starts at text[i] == '<'; 0 if there is none.
size_t SpecialLength(std::wstring_view text, size_t i, Seek& angle, Seek& commentEnd) {
    if (i + 1 >= text.size() || (text[i + 1] != L'!' && text[i + 1] != L'?')) return 0;
    const bool comment = text.compare(i, 4, L"<!--") == 0;
    const size_t close = comment ? commentEnd(i + 4) : angle(i + 2);
    if (close == std::wstring_view::npos) return 0;
    return close + (comment ? 3 : 1) - i;
}

// "00:00:01,000 --> 00:00:04,500 align:start": the two times of a SubRip or WebVTT timing line.
bool TimingLine(std::wstring_view line, double& start, double& end) {
    const size_t arrow = line.find(L"-->");
    if (arrow == std::wstring_view::npos) return false;
    start = ParseTimestamp(line.substr(0, arrow));
    std::wstring_view right = Trim(line.substr(arrow + 3));
    right = right.substr(0, right.find_first_of(L" \t")); // WebVTT cue settings (align:, position:...) are ignored
    end = ParseTimestamp(right);
    return start >= 0.0 && end > start;
}

// "0:00:01.599,0:00:04.160": SBV and SubViewer 2 (the two times of one cue, separated by a comma; a comma may also be
// the decimal mark).
bool TimingPair(std::wstring_view line, double& start, double& end) {
    line = Trim(line);
    size_t comma = line.find(L',');
    for (int attempt = 0; attempt < 3 && comma != std::wstring_view::npos; ++attempt, comma = line.find(L',', comma + 1)) {
        start = ParseTimestamp(line.substr(0, comma));
        end = ParseTimestamp(line.substr(comma + 1));
        if (start >= 0.0 && end > start) return true;
    }
    return false;
}

// SubRip and WebVTT: a timing line, then the text up to a blank line.
std::vector<Cue> ParseTimedText(const std::vector<std::wstring_view>& lines) {
    std::vector<Cue> cues;
    for (size_t i = 0; i < lines.size() && cues.size() < kMaxCues; ++i) {
        Cue cue;
        if (!TimingLine(lines[i], cue.start, cue.end)) continue;
        for (++i; i < lines.size() && !Trim(lines[i]).empty(); ++i) {
            double start = 0.0, end = 0.0;
            if (TimingLine(lines[i], start, end)) { // cue block without a blank line
                --i;
                break;
            }
            // The number of the next cue, when no blank line separates it from this one.
            if (IsDigits(Trim(lines[i])) && i + 1 < lines.size() && TimingLine(lines[i + 1], start, end)) break;
            AppendText(cue.text, StripTags(lines[i]));
        }
        cues.push_back(std::move(cue));
    }
    return cues;
}

// "[br]" of SubViewer is a line break.
std::wstring BreakMarks(std::wstring_view line) {
    std::wstring out;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == L'[' && StartsNoCase(line.substr(i), L"[br]")) {
            out += L'\n';
            i += 3;
        } else out += line[i];
    }
    return out;
}

// SBV (YouTube) and SubViewer 2: "start,end", then the text.
std::vector<Cue> ParsePairs(const std::vector<std::wstring_view>& lines) {
    std::vector<Cue> cues;
    for (size_t i = 0; i < lines.size() && cues.size() < kMaxCues; ++i) {
        Cue cue;
        if (!TimingPair(lines[i], cue.start, cue.end)) continue;
        for (++i; i < lines.size() && !Trim(lines[i]).empty(); ++i) {
            double start = 0.0, end = 0.0;
            if (TimingPair(lines[i], start, end)) {
                --i;
                break;
            }
            AppendText(cue.text, StripTags(BreakMarks(lines[i])));
        }
        cues.push_back(std::move(cue));
    }
    return cues;
}

// ASS/SSA event text: override blocks {\...} and vector drawings removed, \N is a line break, \n and \h a space.
std::wstring AssText(std::wstring_view raw) {
    std::wstring out;
    bool drawing = false;
    Seek brace{raw, L"}"};
    for (size_t i = 0; i < raw.size(); ++i) {
        const wchar_t c = raw[i];
        if (c == L'{') {
            const size_t close = brace(i);
            if (close != std::wstring_view::npos) {
                const std::wstring_view block = raw.substr(i + 1, close - i - 1);
                for (size_t p = block.find(L"\\p"); p != std::wstring_view::npos; p = block.find(L"\\p", p + 2)) {
                    size_t digits = p + 2;
                    while (digits < block.size() && block[digits] >= L'0' && block[digits] <= L'9') ++digits;
                    if (digits > p + 2) drawing = block.substr(p + 2, digits - p - 2).find_first_not_of(L'0') != std::wstring_view::npos; // \p1 draws, \p0 stops
                }
                i = close;
                continue;
            }
        }
        if (drawing) continue;
        if (c == L'\\' && i + 1 < raw.size()) {
            const wchar_t next = raw[i + 1];
            if (next == L'N') {
                out += L'\n';
                ++i;
                continue;
            }
            if (next == L'n' || next == L'h') {
                out += L' ';
                ++i;
                continue;
            }
        }
        out += c;
    }
    return out;
}

// The first `count - 1` comma-separated fields of `text`; the last one keeps the rest (the text of an ASS event has commas).
std::vector<std::wstring_view> SplitFields(std::wstring_view text, size_t count) {
    std::vector<std::wstring_view> fields;
    while (fields.size() + 1 < count) {
        const size_t comma = text.find(L',');
        if (comma == std::wstring_view::npos) break;
        fields.push_back(Trim(text.substr(0, comma)));
        text.remove_prefix(comma + 1);
    }
    fields.push_back(text);
    return fields;
}

// Advanced SubStation Alpha and SubStation Alpha: the Dialogue lines of the [Events] section, in the order that its Format
// line gives.
std::vector<Cue> ParseAss(const std::vector<std::wstring_view>& lines) {
    std::vector<Cue> cues;
    bool events = false;
    size_t startField = 1, endField = 2, textField = 9; // Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text
    for (std::wstring_view line : lines) {
        line = Trim(line);
        if (line.empty() || line.front() == L';') continue;
        if (line.front() == L'[') {
            events = AsciiLower(line) == L"[events]";
            continue;
        }
        if (!events) continue;
        if (StartsNoCase(line, L"format:")) {
            const std::vector<std::wstring_view> names = SplitFields(line.substr(7), 64);
            for (size_t i = 0; i < names.size(); ++i) {
                const std::wstring name = AsciiLower(Trim(names[i]));
                if (name == L"start") startField = i;
                else if (name == L"end") endField = i;
                else if (name == L"text") textField = i;
            }
            continue;
        }
        if (!StartsNoCase(line, L"dialogue:") || cues.size() >= kMaxCues) continue;
        const std::vector<std::wstring_view> fields = SplitFields(Trim(line.substr(9)), textField + 1);
        if (fields.size() <= std::max({startField, endField, textField})) continue;
        Cue cue;
        cue.start = ParseTimestamp(fields[startField]);
        cue.end = ParseTimestamp(fields[endField]);
        AppendText(cue.text, AssText(fields[textField]));
        cues.push_back(std::move(cue));
    }
    return cues;
}

// "{120}{240}text", "{120}{}text": the frames and the rest of the line; false if the line does not start like that.
bool MicroDvdLine(std::wstring_view line, long long& first, long long& last, bool& hasLast, std::wstring_view& body) {
    if (line.empty() || line.front() != L'{') return false;
    const size_t close = line.find(L'}');
    if (close == std::wstring_view::npos || close < 2 || close > 11 || !IsDigits(line.substr(1, close - 1))) return false;
    first = _wtoi64(std::wstring(line.substr(1, close - 1)).c_str());
    if (close + 1 >= line.size() || line[close + 1] != L'{') return false;
    const size_t end = line.find(L'}', close + 1);
    if (end == std::wstring_view::npos || end - close > 12) return false;
    const std::wstring_view second = line.substr(close + 2, end - close - 2);
    hasLast = !second.empty();
    if (hasLast && !IsDigits(second)) return false;
    last = hasLast ? _wtoi64(std::wstring(second).c_str()) : 0;
    body = line.substr(end + 1);
    return true;
}

double Number(std::wstring_view text) {
    wchar_t* stop = nullptr;
    const std::wstring copy(Trim(text));
    const double value = wcstod(copy.c_str(), &stop);
    return copy.empty() || *stop != L'\0' || !std::isfinite(value) ? -1.0 : value;
}

// MicroDVD counts frames; the first line {1}{1}25.000 may give the frame rate. | breaks a line; {y:i} style codes go.
std::vector<Cue> ParseMicroDvd(const std::vector<std::wstring_view>& lines) {
    struct Raw {
        long long first = 0, last = 0;
        bool hasLast = false;
        std::wstring text;
    };
    std::vector<Raw> raws;
    double fps = kDefaultFps;
    bool first = true;
    for (const std::wstring_view raw : lines) {
        const std::wstring_view line = Trim(raw);
        Raw entry;
        std::wstring_view body;
        if (!MicroDvdLine(line, entry.first, entry.last, entry.hasLast, body) || raws.size() >= kMaxCues) continue;
        if (first) {
            first = false;
            const double rate = Number(body);
            if (entry.first <= 1 && rate >= 1.0 && rate <= 120.0) {
                fps = rate;
                continue;
            }
        }
        std::wstring cleaned;
        Seek brace{body, L"}"};
        for (size_t i = 0; i < body.size(); ++i) {
            if (body[i] == L'{') {
                const size_t end = brace(i);
                if (end != std::wstring_view::npos) {
                    i = end;
                    continue;
                }
            }
            cleaned += body[i] == L'|' ? L'\n' : body[i];
        }
        AppendText(entry.text, StripTags(cleaned));
        raws.push_back(std::move(entry));
    }
    std::vector<Cue> cues;
    for (size_t i = 0; i < raws.size(); ++i) {
        Cue cue;
        cue.start = static_cast<double>(raws[i].first) / fps;
        cue.end = raws[i].hasLast ? static_cast<double>(raws[i].last) / fps : i + 1 < raws.size() ? static_cast<double>(raws[i + 1].first) / fps : cue.start + 3.0;
        cue.text = std::move(raws[i].text);
        cues.push_back(std::move(cue));
    }
    return cues;
}

// Value of attribute `name` (lowercase) in `tag`, as written; the search ignores case and namespace prefixes.
std::wstring Attribute(std::wstring_view tag, std::wstring_view name) {
    const std::wstring lower = AsciiLower(tag);
    for (size_t at = lower.find(name); at != std::wstring::npos; at = lower.find(name, at + 1)) {
        if (at > 0 && !iswspace(lower[at - 1]) && lower[at - 1] != L':') continue;
        size_t i = at + name.size();
        while (i < tag.size() && iswspace(tag[i])) ++i;
        if (i >= tag.size() || tag[i] != L'=') continue;
        ++i;
        while (i < tag.size() && iswspace(tag[i])) ++i;
        if (i < tag.size() && (tag[i] == L'"' || tag[i] == L'\'')) {
            const size_t close = tag.find(tag[i], i + 1);
            return std::wstring(tag.substr(i + 1, close == std::wstring_view::npos ? std::wstring_view::npos : close - i - 1));
        }
        const size_t stop = tag.find_first_of(L" \t\r\n/>", i);
        return std::wstring(tag.substr(i, stop == std::wstring_view::npos ? std::wstring_view::npos : stop - i));
    }
    return {};
}

// Name of the tag whose text after '<' is `tag`: lowercase, without a closing slash or a namespace prefix ("/tt:Br" gives "br").
std::wstring TagName(std::wstring_view tag) {
    size_t i = !tag.empty() && tag.front() == L'/' ? 1 : 0;
    const size_t start = i;
    while (i < tag.size() && !iswspace(tag[i]) && tag[i] != L'/' && tag[i] != L'>') ++i;
    std::wstring name = AsciiLower(tag.substr(start, i - start));
    if (const size_t colon = name.rfind(L':'); colon != std::wstring::npos) name.erase(0, colon + 1);
    return name;
}

// The text of an HTML or XML fragment: tags and comments removed, <br> as a line break, the white space of the markup
// collapsed, character references decoded (those of HTML if `html`, else the five of XML), CDATA as it is.
std::wstring MarkupText(std::wstring_view raw, bool html) {
    std::wstring plain, run;
    Seek angle{raw, L">"}, commentEnd{raw, L"-->"}, cdataEnd{raw, L"]]>"};
    const auto flush = [&] {
        plain += text::DecodeEntities(run, html);
        run.clear();
    };
    for (size_t i = 0; i < raw.size();) {
        if (raw.compare(i, 9, L"<![CDATA[") == 0) {
            const size_t end = cdataEnd(i + 9);
            flush();
            plain.append(raw.substr(i + 9, end == std::wstring_view::npos ? std::wstring_view::npos : end - i - 9));
            i = end == std::wstring_view::npos ? raw.size() : end + 3;
        } else if (raw[i] == L'<') {
            const bool comment = raw.compare(i, 4, L"<!--") == 0;
            const size_t close = comment ? commentEnd(i + 4) : angle(i);
            if (close == std::wstring_view::npos) { // "<" without its ">" is a character
                run += raw[i++];
                continue;
            }
            if (!comment && TagName(raw.substr(i + 1, close - i - 1)) == L"br") run += L'\n';
            i = close + (comment ? 3 : 1);
        } else {
            const wchar_t c = raw[i++];
            if (iswspace(c)) {
                if (!run.empty() && run.back() != L' ' && run.back() != L'\n') run += L' ';
            } else run += c;
        }
    }
    flush();
    std::replace(plain.begin(), plain.end(), L'\u00A0', L' ');
    return plain;
}

// <SYNC Start=1000><P Class=ENCC>text: a cue lasts until the next SYNC of its language; &nbsp; clears the screen.
std::vector<Cue> ParseSami(std::wstring_view text) {
    struct Entry {
        double start = 0.0;
        std::wstring language, text;
    };
    const std::wstring lower = AsciiLower(text);
    const size_t bodyEnd = std::min(lower.find(L"</body"), text.size()); // the SYNCs after it are not part of the document
    std::vector<Entry> entries;
    for (size_t at = lower.find(L"<sync"); at < bodyEnd && entries.size() < 2 * kMaxCues;) {
        const size_t tagEnd = lower.find(L'>', at);
        if (tagEnd == std::wstring::npos) break;
        const double start = Number(Attribute(text.substr(at, tagEnd - at), L"start"));
        const size_t next = lower.find(L"<sync", tagEnd);
        const size_t stop = std::min(next, bodyEnd);
        at = next;
        if (start < 0.0 || stop <= tagEnd) continue;
        const std::wstring_view body = text.substr(tagEnd + 1, stop - tagEnd - 1);
        const std::wstring_view bodyLower(lower.data() + tagEnd + 1, stop - tagEnd - 1);
        std::vector<size_t> paragraphs; // several languages may share one SYNC
        for (size_t p = bodyLower.find(L"<p"); p != std::wstring_view::npos; p = bodyLower.find(L"<p", p + 2))
            if (p + 2 >= bodyLower.size() || bodyLower[p + 2] == L'>' || iswspace(bodyLower[p + 2])) paragraphs.push_back(p);
        if (paragraphs.empty()) {
            Entry entry;
            entry.start = start / 1000.0;
            AppendText(entry.text, MarkupText(body, true));
            entries.push_back(std::move(entry));
            continue;
        }
        for (size_t k = 0; k < paragraphs.size(); ++k) {
            const std::wstring_view part = body.substr(paragraphs[k], (k + 1 < paragraphs.size() ? paragraphs[k + 1] : body.size()) - paragraphs[k]);
            const size_t close = part.find(L'>');
            if (close == std::wstring_view::npos) continue;
            Entry entry;
            entry.start = start / 1000.0;
            entry.language = AsciiLower(Attribute(part.substr(0, close), L"class"));
            AppendText(entry.text, MarkupText(part.substr(close + 1), true));
            entries.push_back(std::move(entry));
        }
    }
    // Several languages may share one file: the one with the most lines.
    std::map<std::wstring, size_t> lines;
    for (const Entry& entry : entries)
        if (!entry.text.empty()) ++lines[entry.language];
    std::wstring chosen;
    size_t best = 0;
    for (const Entry& entry : entries) {
        const auto found = lines.find(entry.language);
        if (found != lines.end() && found->second > best) {
            best = found->second;
            chosen = entry.language;
        }
    }
    std::vector<const Entry*> group;
    for (const Entry& entry : entries)
        if (entry.language == chosen) group.push_back(&entry);
    std::vector<Cue> cues;
    for (size_t i = 0; i < group.size(); ++i) {
        if (group[i]->text.empty()) continue;
        Cue cue;
        cue.start = group[i]->start;
        cue.end = i + 1 < group.size() && group[i + 1]->start > cue.start ? group[i + 1]->start : cue.start + 4.0;
        cue.text = group[i]->text;
        cues.push_back(std::move(cue));
    }
    return cues;
}

// TTML clock time (hh:mm:ss.fff, hh:mm:ss:frames) or offset time (1.5s, 250ms, 2m, 1h, 30f, 123456t).
double TtmlTime(std::wstring_view value, double tickRate, double frameRate) {
    value = Trim(value);
    if (value.empty()) return -1.0;
    if (value.find(L':') != std::wstring_view::npos) {
        const auto colons = std::count(value.begin(), value.end(), L':');
        if (colons == 2) return ParseTimestamp(value);
        if (colons != 3) return -1.0;
        const size_t last = value.rfind(L':');
        const double seconds = ParseTimestamp(value.substr(0, last)), frames = Number(value.substr(last + 1));
        return seconds < 0.0 || frames < 0.0 ? -1.0 : seconds + frames / frameRate;
    }
    const size_t unit = value.find_first_not_of(L"0123456789.");
    if (unit == std::wstring_view::npos || unit == 0) return -1.0;
    const double number = Number(value.substr(0, unit));
    const std::wstring_view metric = Trim(value.substr(unit));
    if (number < 0.0) return -1.0;
    if (metric == L"h") return number * 3600.0;
    if (metric == L"m") return number * 60.0;
    if (metric == L"s") return number;
    if (metric == L"ms") return number / 1000.0;
    if (metric == L"f") return number / frameRate;
    if (metric == L"t") return number / tickRate;
    return -1.0;
}

// Position of the first closing tag named `name` (any namespace prefix) from `from`; npos if there is none.
size_t FindClosingTag(std::wstring_view text, size_t from, std::wstring_view name) {
    for (size_t at = text.find(L"</", from); at != std::wstring_view::npos; at = text.find(L"</", at + 2)) {
        const size_t close = text.find(L'>', at);
        if (close == std::wstring_view::npos) return std::wstring_view::npos;
        if (TagName(text.substr(at + 1, close - at - 1)) == name) return at;
    }
    return std::wstring_view::npos;
}

// TTML and DFXP: <p begin="00:00:01.000" end="00:00:03.000">text<br/>more</p> (dur= instead of end= too), in any
// namespace prefix.
std::vector<Cue> ParseTtml(std::wstring_view text) {
    std::vector<Cue> cues;
    double frameRate = 30.0, tickRate = 1.0;
    Seek angle{text, L">"}, commentEnd{text, L"-->"}, cdataEnd{text, L"]]>"};
    for (size_t at = text.find(L'<'); at != std::wstring_view::npos && cues.size() < kMaxCues; at = text.find(L'<', at)) {
        if (text.compare(at, 9, L"<![CDATA[") == 0) {
            const size_t end = cdataEnd(at);
            at = end == std::wstring_view::npos ? text.size() : end + 3;
            continue;
        }
        if (const size_t special = SpecialLength(text, at, angle, commentEnd)) {
            at += special;
            continue;
        }
        const size_t close = angle(at);
        if (close == std::wstring_view::npos) break;
        const std::wstring_view tag = text.substr(at + 1, close - at - 1);
        const std::wstring name = TagName(tag);
        if (name == L"tt" && tag.front() != L'/') {
            const double rate = Number(Attribute(tag, L"framerate")), sub = Number(Attribute(tag, L"subframerate"));
            const std::wstring multiplier = Attribute(tag, L"frameratemultiplier");
            if (rate > 0.0) {
                frameRate = rate;
                const size_t space = multiplier.find(L' ');
                const double numerator = space == std::wstring::npos ? -1.0 : Number(multiplier.substr(0, space));
                const double denominator = space == std::wstring::npos ? -1.0 : Number(multiplier.substr(space + 1));
                if (numerator > 0.0 && denominator > 0.0) frameRate *= numerator / denominator;
                tickRate = frameRate * (sub > 0.0 ? sub : 1.0);
            }
            if (const double ticks = Number(Attribute(tag, L"tickrate")); ticks > 0.0) tickRate = ticks;
        }
        at = close + 1;
        if (name != L"p" || tag.front() == L'/' || tag.back() == L'/') continue;
        const size_t end = FindClosingTag(text, close + 1, L"p");
        const size_t stop = end == std::wstring_view::npos ? text.size() : end;
        Cue cue;
        cue.start = TtmlTime(Attribute(tag, L"begin"), tickRate, frameRate);
        const std::wstring finish = Attribute(tag, L"end");
        cue.end = !finish.empty() ? TtmlTime(finish, tickRate, frameRate) : cue.start + TtmlTime(Attribute(tag, L"dur"), tickRate, frameRate);
        AppendText(cue.text, MarkupText(text.substr(close + 1, stop - close - 1), false));
        cues.push_back(std::move(cue));
        at = stop;
    }
    return cues;
}

enum class Format { TimedText, Pairs, Ass, MicroDvd, Sami, Ttml };

std::vector<Cue> Finish(std::vector<Cue> cues) {
    cues.erase(std::remove_if(cues.begin(), cues.end(), [](const Cue& cue) { return cue.text.empty() || !(cue.start >= 0.0) || !(cue.end > cue.start); }),
               cues.end());
    std::stable_sort(cues.begin(), cues.end(), [](const Cue& a, const Cue& b) { return a.start < b.start; });
    double reach = 0.0;
    for (Cue& cue : cues) {
        reach = std::max(reach, cue.end);
        cue.reach = reach;
    }
    return cues;
}

// Cues showing at `seconds`, the one that started last first. `visit` returns true to stop.
template <class Visit>
void ForEachShowing(const std::vector<Cue>& cues, double seconds, Visit&& visit) {
    auto it = std::upper_bound(cues.begin(), cues.end(), seconds, [](double t, const Cue& cue) { return t < cue.start; });
    for (size_t steps = 0; it != cues.begin() && steps < kLookBack; ++steps) {
        --it;
        if (it->reach > 0.0 && it->reach <= seconds) break; // no cue up to this one lasts until `seconds`
        if (seconds < it->end && visit(*it)) return;
    }
}

} // namespace

double ParseTimestamp(std::wstring_view text) {
    text = Trim(text);
    double parts[3]{};
    int count = 0;
    double fraction = 0.0;
    size_t i = 0;
    while (i < text.size()) {
        if (count >= 3) return -1.0;
        size_t digits = 0;
        double value = 0.0;
        while (i < text.size() && text[i] >= L'0' && text[i] <= L'9') {
            value = value * 10.0 + (text[i] - L'0');
            ++i;
            ++digits;
        }
        if (!digits || digits > 3) return -1.0;
        parts[count++] = value;
        if (i == text.size()) break;
        if (text[i] == L':') {
            if (++i == text.size()) return -1.0;
            continue;
        }
        if (text[i] == L',' || text[i] == L'.') {
            ++i;
            double scale = 0.1;
            size_t decimals = 0;
            while (i < text.size() && text[i] >= L'0' && text[i] <= L'9' && decimals < 9) {
                fraction += (text[i] - L'0') * scale;
                scale /= 10.0;
                ++i;
                ++decimals;
            }
            if (!decimals || i != text.size()) return -1.0;
            break;
        }
        return -1.0;
    }
    if (count < 2) return -1.0;
    const double hours = count == 3 ? parts[0] : 0.0, minutes = parts[count - 2], seconds = parts[count - 1];
    if (minutes >= 60.0 || seconds >= 60.0) return -1.0;
    return hours * 3600.0 + minutes * 60.0 + seconds + fraction;
}

std::wstring StripTags(std::wstring_view text) {
    std::wstring kept;
    kept.reserve(text.size());
    Seek angle{text, L">"}, commentEnd{text, L"-->"}, brace{text, L"}"};
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c == L'<') {
            bool lineBreak = false;
            if (const size_t length = TagLength(text, i, lineBreak, angle)) {
                if (lineBreak) kept += L'\n';
                i += length - 1;
                continue;
            }
            if (const size_t length = SpecialLength(text, i, angle, commentEnd)) {
                i += length - 1;
                continue;
            }
        } else if (c == L'{' && i + 1 < text.size() && text[i + 1] == L'\\') {
            const size_t close = brace(i);
            if (close != std::wstring_view::npos) {
                i = close;
                continue;
            }
        }
        kept += c;
    }
    return Entities(kept);
}

std::vector<Cue> Parse(std::wstring_view text) {
    const std::vector<std::wstring_view> lines = SplitLines(text);
    const std::wstring head = AsciiLower(text.substr(0, 1 << 16));
    const auto has = [&](std::wstring_view marker) { return head.find(marker) != std::wstring::npos; };
    std::vector<Format> order; // the format that the content points to, then the others in case it was wrong
    const auto want = [&](Format format) {
        if (std::find(order.begin(), order.end(), format) == order.end()) order.push_back(format);
    };
    if (has(L"[events]") || has(L"[script info]")) want(Format::Ass);
    if (has(L"<sync")) want(Format::Sami);
    if (has(L"<tt") && has(L"begin")) want(Format::Ttml);
    if (has(L"-->")) want(Format::TimedText);
    for (const Format format : {Format::MicroDvd, Format::Pairs, Format::TimedText, Format::Ass, Format::Sami, Format::Ttml}) want(format);
    for (const Format format : order) {
        std::vector<Cue> cues;
        switch (format) {
        case Format::TimedText: cues = ParseTimedText(lines); break;
        case Format::Pairs: cues = ParsePairs(lines); break;
        case Format::Ass: cues = ParseAss(lines); break;
        case Format::MicroDvd: cues = ParseMicroDvd(lines); break;
        case Format::Sami: cues = ParseSami(text); break;
        case Format::Ttml: cues = ParseTtml(text); break;
        }
        cues = Finish(std::move(cues));
        if (!cues.empty()) return cues;
    }
    return {};
}

std::wstring DecodeText(const std::string& bytes) { return text::DecodeBytes(bytes); }

const Cue* Find(const std::vector<Cue>& cues, double seconds) {
    const Cue* found = nullptr;
    ForEachShowing(cues, seconds, [&](const Cue& cue) {
        found = &cue;
        return true;
    });
    return found;
}

std::wstring TextAt(const std::vector<Cue>& cues, double seconds) {
    std::vector<const Cue*> showing; // the one that started last first
    double nearest = 0.0;            // start of the cue accepted last: the closest one that started after the next candidate
    ForEachShowing(cues, seconds, [&](const Cue& cue) {
        if (!showing.empty() && cue.end - nearest <= kSloppyOverlap) return false;
        showing.push_back(&cue);
        nearest = cue.start;
        return showing.size() >= kMaxLines;
    });
    std::wstring result;
    std::vector<std::wstring_view> shown;
    size_t count = 0;
    for (auto it = showing.rbegin(); it != showing.rend(); ++it) {
        std::vector<std::wstring_view> own;
        for (const std::wstring_view line : SplitLines((*it)->text)) {
            if (line.empty()) continue;
            own.push_back(line);
            if (count < kMaxLines && std::find(shown.begin(), shown.end(), line) == shown.end()) {
                if (!result.empty()) result += L'\n';
                result += line;
                ++count;
            }
        }
        shown.insert(shown.end(), own.begin(), own.end());
    }
    return result;
}

bool IsSubtitleFile(const std::filesystem::path& path) {
    const std::wstring ext = AsciiLower(path.extension().wstring());
    return std::find(std::begin(kExtensions), std::end(kExtensions), ext) != std::end(kExtensions);
}

const wchar_t* OpenPatterns() { return L"*.srt;*.vtt;*.ass;*.ssa;*.sub;*.sbv;*.smi;*.sami;*.ttml;*.dfxp"; }

std::vector<std::filesystem::path> FindSidecars(const std::filesystem::path& media, std::wstring_view language) {
    struct Hit {
        std::filesystem::path path;
        std::wstring name;
        int rank = 0, depth = 0;
    };
    std::vector<Hit> hits;
    const std::wstring stem = Lower(media.stem().wstring());
    if (stem.empty()) return {};
    const std::wstring wanted = stem + L"." + Lower(std::wstring(language));
    std::filesystem::path folder = media.parent_path();
    if (folder.empty()) folder = L".";
    const auto scan = [&](const std::filesystem::path& where, int depth) {
        std::error_code error;
        std::filesystem::directory_iterator it(where, std::filesystem::directory_options::skip_permission_denied, error);
        size_t visited = 0;
        for (const std::filesystem::directory_iterator end; !error && it != end && visited < 5000; it.increment(error), ++visited) {
            std::error_code status;
            const std::filesystem::path& path = it->path();
            if (!IsSubtitleFile(path) || !it->is_regular_file(status)) continue;
            const std::wstring name = Lower(path.stem().wstring());
            if (name != stem && !(name.size() > stem.size() && name.compare(0, stem.size(), stem) == 0 && name[stem.size()] == L'.')) continue;
            const int rank = !language.empty() && name.compare(0, wanted.size(), wanted) == 0 ? 0 : name == stem ? 1 : 2;
            hits.push_back({path, Lower(path.filename().wstring()), rank, depth});
        }
    };
    scan(folder, 0);
    scan(folder / L"Subs", 1);
    scan(folder / L"Subtitles", 1);
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        return a.depth != b.depth ? a.depth < b.depth : a.name < b.name;
    });
    std::vector<std::filesystem::path> found;
    for (Hit& hit : hits) found.push_back(std::move(hit.path));
    return found;
}

bool LoadSubtitles(const std::filesystem::path& path, std::vector<Cue>& cues) {
    cues.clear();
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size == 0 || size > (8u << 20)) return false;
    std::ifstream file(path, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (!file && !file.eof()) return false;
    cues = Parse(DecodeText(bytes));
    return !cues.empty();
}

} // namespace maximus_studio::subtitles
