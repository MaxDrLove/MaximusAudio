// Implementation of the Unicode helpers declared in UnicodeText.h (see that header for the contract of each function).
// Used all over the studio wherever text from tags, web services, subtitles or the user is compared, searched, sorted
// or displayed. Stateless and thread-safe: the only shared state is the lazily loaded ICU function table.
//
// All text is UTF-16 (wchar_t) with code points handled explicitly: Next and Append read and write surrogate pairs,
// and a lone surrogate is reported instead of being trusted. The Unicode tables come from Windows (NormalizeString,
// LCMapStringEx, FindNLSStringEx, CompareStringEx, GetStringTypeW, and for legacy encodings the ICU and mlang
// charset detectors); this file only adds the rules Windows does not provide.
#include "UnicodeText.h"

#include <windows.h>
#include <mlang.h>
#include <wrl/client.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <iterator>

namespace maximus_studio::text {
namespace {

// ---- UTF-16 code point access ----

// A supplementary code point is stored as a high surrogate (D800..DBFF) followed by a low one (DC00..DFFF).
bool IsHigh(wchar_t c) { return c >= 0xD800 && c <= 0xDBFF; }
bool IsLow(wchar_t c) { return c >= 0xDC00 && c <= 0xDFFF; }

// U+FDD0..U+FDEF and the last two code points of every plane: NormalizeString refuses them (error 1113).
bool IsNoncharacter(char32_t c) { return (c >= 0xFDD0 && c <= 0xFDEF) || (c <= 0x10FFFF && (c & 0xFFFE) == 0xFFFE); }

// Next code point of `text` from `i`; `lone` tells a surrogate without its pair (returned as is).
char32_t Next(std::wstring_view text, size_t& i, bool& lone) {
    const wchar_t c = text[i++];
    lone = false;
    if (IsHigh(c) && i < text.size() && IsLow(text[i]))
        return 0x10000 + ((static_cast<char32_t>(c) - 0xD800) << 10) + (static_cast<char32_t>(text[i++]) - 0xDC00);
    lone = IsHigh(c) || IsLow(c);
    return c;
}

// Inverse of Next: writes one code point as one or two UTF-16 units.
void Append(std::wstring& out, char32_t c) {
    if (c >= 0x10000) {
        c -= 0x10000;
        out += static_cast<wchar_t>(0xD800 + (c >> 10));
        out += static_cast<wchar_t>(0xDC00 + (c & 0x3FF));
    } else out += static_cast<wchar_t>(c);
}

// What NormalizeString can take: no lone surrogate, no noncharacter.
std::wstring Scrubbed(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        bool lone = false;
        const char32_t c = Next(text, i, lone);
        if (!lone && !IsNoncharacter(c)) Append(out, c);
    }
    return out;
}

// NormalizeString wrapper: the text is scrubbed first, then Windows is asked for the output size and for the result. The
// size can change between the two calls (it is only an estimate), so the conversion is retried up to four times on
// ERROR_INSUFFICIENT_BUFFER. Any other failure returns the scrubbed text unchanged rather than losing it.
std::wstring Normalize(NORM_FORM form, std::wstring_view text) {
    std::wstring clean = Scrubbed(text);
    if (clean.empty() || clean.size() > INT_MAX / 4) return clean;
    const int length = static_cast<int>(clean.size());
    int size = NormalizeString(form, clean.data(), length, nullptr, 0);
    for (int attempt = 0; attempt < 4 && size > 0; ++attempt) {
        std::wstring out(static_cast<size_t>(size), L'\0');
        const int written = NormalizeString(form, clean.data(), length, out.data(), size);
        if (written > 0) {
            out.resize(static_cast<size_t>(written));
            return out;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
        size = -written; // the new estimate
    }
    return clean;
}

// Diacritics of the Latin, Greek and Cyrillic scripts and the vowel points of Hebrew and Arabic. The Kana voicing marks
// (U+3099, U+309A) are not in the list: ガ and カ are different letters.
// The four Hebrew code points excluded from the 0591..05C7 range (maqaf, paseq, sof pasuq, nun hafukha) are
// punctuation, not marks, so they must survive.
bool IsFoldedMark(char32_t c) {
    return (c >= 0x0300 && c <= 0x036F) || (c >= 0x1AB0 && c <= 0x1AFF) || (c >= 0x1DC0 && c <= 0x1DFF) ||
           (c >= 0x20D0 && c <= 0x20FF) || (c >= 0xFE20 && c <= 0xFE2F) || (c >= 0x0591 && c <= 0x05C7 && c != 0x05BE && c != 0x05C0 &&
           c != 0x05C3 && c != 0x05C6) || (c >= 0x0610 && c <= 0x061A) || (c >= 0x064B && c <= 0x065F) || c == 0x0670;
}

// Outside the BMP, GetStringTypeW sees only surrogates: the scripts there (CJK extensions, Adlam, historic scripts) are
// letters, the blocks below are symbols (musical, emoji, pictographs, regional indicators), tags, variation selectors
// or private use. Mathematical letters never get here: compatibility decomposition makes them plain letters.
bool IsSupplementaryLetter(char32_t c) {
    return c >= 0x10000 && !(c >= 0x1D000 && c <= 0x1D24F) && !(c >= 0x1D300 && c <= 0x1D35F) && !(c >= 0x1F000 && c <= 0x1FBEF) &&
           !(c >= 0xE0000 && c <= 0xE01EF) && c < 0xF0000;
}

// Latin letters that have no canonical decomposition, so stripping marks cannot reach them; FoldKey maps them to their
// usual ASCII spelling (several letters for the ligatures). Returns null for any other character.
const wchar_t* FoldedLetter(char32_t c) {
    switch (c) {
    case 0x00F8: return L"o";  // ø
    case 0x00E6: return L"ae"; // æ
    case 0x00DF: return L"ss"; // ß
    case 0x0142: return L"l";  // ł
    case 0x0111: return L"d";  // đ
    case 0x00F0: return L"d";  // ð
    case 0x00FE: return L"th"; // þ
    case 0x0153: return L"oe"; // œ
    case 0x0131: return L"i";  // dotless ı
    case 0x0127: return L"h";  // ħ
    case 0x0167: return L"t";  // ŧ
    default: return nullptr;
    }
}

// The 26 letters that come in pairs to spell a flag; Graphemes counts each pair as one character.
bool IsRegionalIndicator(char32_t c) { return c >= 0x1F1E6 && c <= 0x1F1FF; }

// A letter, a digit, or a mark that stays with its letter: what FoldKey keeps.
bool IsWordCharacter(char32_t c) {
    if (c >= 0x10000) return IsSupplementaryLetter(c);
    const wchar_t unit = static_cast<wchar_t>(c);
    WORD kind = 0, mark = 0;
    return GetStringTypeW(CT_CTYPE1, &unit, 1, &kind) && GetStringTypeW(CT_CTYPE3, &unit, 1, &mark) &&
           ((kind & (C1_ALPHA | C1_DIGIT)) || (mark & (C3_NONSPACING | C3_VOWELMARK)));
}

// Names of U+00A0..U+00FF in order (the HTML 4 Latin-1 entities).
constexpr const wchar_t* kLatin1[96] = {
    L"nbsp", L"iexcl", L"cent", L"pound", L"curren", L"yen", L"brvbar", L"sect", L"uml", L"copy", L"ordf", L"laquo", L"not", L"shy",
    L"reg", L"macr", L"deg", L"plusmn", L"sup2", L"sup3", L"acute", L"micro", L"para", L"middot", L"cedil", L"sup1", L"ordm",
    L"raquo", L"frac14", L"frac12", L"frac34", L"iquest", L"Agrave", L"Aacute", L"Acirc", L"Atilde", L"Auml", L"Aring", L"AElig",
    L"Ccedil", L"Egrave", L"Eacute", L"Ecirc", L"Euml", L"Igrave", L"Iacute", L"Icirc", L"Iuml", L"ETH", L"Ntilde", L"Ograve",
    L"Oacute", L"Ocirc", L"Otilde", L"Ouml", L"times", L"Oslash", L"Ugrave", L"Uacute", L"Ucirc", L"Uuml", L"Yacute", L"THORN",
    L"szlig", L"agrave", L"aacute", L"acirc", L"atilde", L"auml", L"aring", L"aelig", L"ccedil", L"egrave", L"eacute", L"ecirc",
    L"euml", L"igrave", L"iacute", L"icirc", L"iuml", L"eth", L"ntilde", L"ograve", L"oacute", L"ocirc", L"otilde", L"ouml",
    L"divide", L"oslash", L"ugrave", L"uacute", L"ucirc", L"uuml", L"yacute", L"thorn", L"yuml"};

// Named references beyond Latin-1 that real pages use (punctuation, quotes, arrows, a few symbols); only read in html mode.
struct NamedEntity {
    const wchar_t* name;
    char32_t value;
};
constexpr NamedEntity kNamedEntities[] = {
    {L"hellip", 0x2026}, {L"ndash", 0x2013}, {L"mdash", 0x2014}, {L"lsquo", 0x2018}, {L"rsquo", 0x2019}, {L"sbquo", 0x201A},
    {L"ldquo", 0x201C}, {L"rdquo", 0x201D}, {L"bdquo", 0x201E}, {L"dagger", 0x2020}, {L"Dagger", 0x2021}, {L"bull", 0x2022},
    {L"permil", 0x2030}, {L"lsaquo", 0x2039}, {L"rsaquo", 0x203A}, {L"euro", 0x20AC}, {L"trade", 0x2122}, {L"larr", 0x2190},
    {L"rarr", 0x2192}, {L"hearts", 0x2665}, {L"spades", 0x2660}, {L"clubs", 0x2663}, {L"diams", 0x2666}, {L"lrm", 0x200E},
    {L"rlm", 0x200F}, {L"zwj", 0x200D}, {L"zwnj", 0x200C}, {L"ensp", 0x2002}, {L"emsp", 0x2003}, {L"thinsp", 0x2009},
    {L"OElig", 0x152}, {L"oelig", 0x153}, {L"Scaron", 0x160}, {L"scaron", 0x161}, {L"Yuml", 0x178}, {L"fnof", 0x192},
    {L"circ", 0x2C6}, {L"tilde", 0x2DC}, {L"minus", 0x2212}, {L"infin", 0x221E}, {L"ne", 0x2260}, {L"le", 0x2264},
    {L"ge", 0x2265}, {L"frasl", 0x2044}, {L"prime", 0x2032}, {L"Prime", 0x2033}};

// Code point of a named reference (the text between the ampersand and the semicolon), or 0 if unknown. The five XML
// names are always known; the HTML tables only when html is set.
char32_t EntityValue(std::wstring_view name, bool html) {
    if (name == L"amp") return L'&';
    if (name == L"lt") return L'<';
    if (name == L"gt") return L'>';
    if (name == L"quot") return L'"';
    if (name == L"apos") return L'\'';
    if (!html) return 0;
    for (size_t i = 0; i < std::size(kLatin1); ++i)
        if (name == kLatin1[i]) return static_cast<char32_t>(0xA0 + i);
    for (const NamedEntity& entity : kNamedEntities)
        if (name == entity.name) return entity.value;
    return 0;
}

// Windows-1252 meaning of the numeric references U+0080..U+009F, as browsers read them (0 = no mapping).
constexpr char32_t kCp1252Controls[32] = {0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
                                          0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178};

// Joins its predecessor in a user-perceived character.
// Used by Graphemes. Explicit ranges cover characters that GetStringTypeW may not flag as a mark: joiners, variation
// selectors, emoji skin tones, tag characters, Hangul jamo vowels and endings, and the kana voicing marks. Everything
// else in the BMP extends only if GetStringTypeW calls it a combining mark; other supplementary characters never do.
bool IsExtend(char32_t c) {
    if (c == 0x200C || c == 0x200D || (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xE0100 && c <= 0xE01EF) ||
        (c >= 0x1F3FB && c <= 0x1F3FF) || (c >= 0xE0020 && c <= 0xE007F) || (c >= 0x1160 && c <= 0x11FF) ||
        (c >= 0xD7B0 && c <= 0xD7FF) || c == 0x3099 || c == 0x309A)
        return true;
    if (c >= 0x10000) return false;
    const wchar_t unit = static_cast<wchar_t>(c);
    WORD type = 0;
    return GetStringTypeW(CT_CTYPE3, &unit, 1, &type) && (type & (C3_NONSPACING | C3_VOWELMARK));
}

} // namespace

// ---- Public API (contracts are documented in UnicodeText.h) ----

bool IsWellFormed(std::wstring_view text) {
    for (size_t i = 0; i < text.size();) {
        bool lone = false;
        Next(text, i, lone);
        if (lone) return false;
    }
    return true;
}

std::wstring Nfc(std::wstring_view text) { return Normalize(NormalizationC, text); }

// Unicode White_Space: the C0 line and tab controls, NEL, NBSP, the Ogham space, the U+2000 block, the line and paragraph
// separators, the narrow and medium math spaces, and the ideographic space.
bool IsSpace(char32_t c) {
    return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
           c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

// Characters that print nothing but corrupt matching and layout: controls that are not whitespace, soft hyphen, bidi marks
// and embeddings, zero-width space, word joiner and the invisible operators, BOM, interlinear annotations, noncharacters
// and a few script-specific format controls. ZWJ and ZWNJ (U+200D, U+200C) are not listed: they change how text is shaped.
bool IsInvisible(char32_t c) {
    if (c < 0x20 || (c >= 0x7F && c <= 0x9F)) return !IsSpace(c);
    return c == 0x00AD || c == 0x061C || c == 0x180E || c == 0x200B || c == 0x200E || c == 0x200F ||
           (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0xFEFF || (c >= 0xFFF9 && c <= 0xFFFB) ||
           c == 0xFFFE || c == 0xFFFF || (c >= 0x1BCA0 && c <= 0x1BCA3) || (c >= 0x1D173 && c <= 0x1D17A) || c == 0xE0001;
}

// Scripts written without spaces between words, where one character is already a unit of meaning: CJK radicals and
// symbols, kana (without the middle dot, which is punctuation), Hangul, Yi, compatibility ideographs, half-width
// katakana and the supplementary ideograph planes.
bool IsIdeographic(char32_t c) {
    return (c >= 0x2E80 && c <= 0x2FDF) || (c >= 0x3005 && c <= 0x3007) || (c >= 0x3021 && c <= 0x3029) ||
           (c >= 0x3038 && c <= 0x303B) || (c >= 0x3041 && c <= 0x30FF && c != 0x30FB) || (c >= 0x3131 && c <= 0x318E) ||
           (c >= 0x31F0 && c <= 0x31FF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) ||
           (c >= 0xA000 && c <= 0xA4CF) || (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xF900 && c <= 0xFAFF) ||
           (c >= 0xFF66 && c <= 0xFF9D) || (c >= 0x20000 && c <= 0x3FFFF);
}

// The pending-space flag turns any run of spaces into a single one and drops leading and trailing spaces: the space is
// only written once a visible character follows, and only when something was already written.
std::wstring CleanQuery(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    bool space = false;
    for (size_t i = 0; i < text.size();) {
        bool lone = false;
        const char32_t c = Next(text, i, lone);
        if (lone) continue;
        if (IsSpace(c)) {
            space = !out.empty();
            continue;
        }
        if (IsInvisible(c)) continue;
        if (space) out += L' ';
        space = false;
        Append(out, c);
    }
    return Nfc(out);
}

size_t CodePoints(std::wstring_view text) {
    size_t count = 0;
    for (size_t i = 0; i < text.size(); ++count) {
        bool lone = false;
        Next(text, i, lone);
    }
    return count;
}

// A simplified version of the extended grapheme cluster rules, as a one-pass state machine. A code point starts a new
// character unless it extends the previous one (IsExtend), follows a ZWJ (joined), is the second half of a flag
// (flagOpen: an odd number of regional indicators so far) or is the LF of a CR LF pair.
size_t Graphemes(std::wstring_view text) {
    size_t count = 0;
    bool joined = false, flagOpen = false, carriageReturn = false;
    for (size_t i = 0; i < text.size();) {
        bool lone = false;
        const char32_t c = Next(text, i, lone);
        const bool regional = IsRegionalIndicator(c);
        if (!count) ++count;
        else if (regional && flagOpen) {
            // second half of a flag
        } else if (c == 0x0A && carriageReturn) {
            // CR LF is one character
        } else if (!IsExtend(c) && !joined) ++count;
        flagOpen = regional && !flagOpen;
        joined = c == 0x200D;
        carriageReturn = c == 0x0D;
    }
    return count;
}

char32_t FirstCodePoint(std::wstring_view text) {
    if (text.empty()) return 0;
    size_t i = 0;
    bool lone = false;
    return Next(text, i, lone);
}

// Windows may need a different output size than the input, so the size is asked first. Any failure returns the text as is.
std::wstring Lower(std::wstring_view text) {
    if (text.empty() || text.size() > INT_MAX / 2) return std::wstring(text);
    const int length = static_cast<int>(text.size());
    const DWORD flags = LCMAP_LOWERCASE | LCMAP_LINGUISTIC_CASING;
    const int size = LCMapStringEx(LOCALE_NAME_INVARIANT, flags, text.data(), length, nullptr, 0, nullptr, nullptr, 0);
    if (size <= 0) return std::wstring(text);
    std::wstring out(static_cast<size_t>(size), L'\0');
    const int written = LCMapStringEx(LOCALE_NAME_INVARIANT, flags, text.data(), length, out.data(), size, nullptr, nullptr, 0);
    if (written <= 0) return std::wstring(text);
    out.resize(static_cast<size_t>(written));
    return out;
}

// Undoes UTF-8 text that was decoded as Windows-1252. Quick rejects first: the text needs one of the typical lead
// characters (the Latin-1 letters that UTF-8 lead bytes C2, C3, E2, E3 and F0 turn into), at least one non-ASCII
// character, and nothing above U+2122, which is the highest character Windows-1252 can produce. Then the characters
// are turned back into bytes (any character that does not round-trip aborts) and the bytes are decoded as strict UTF-8;
// if they are not valid UTF-8, the text was not mojibake and is returned unchanged.
std::wstring RepairMojibake(std::wstring_view text) {
    const bool marker = std::any_of(text.begin(), text.end(), [](wchar_t c) {
        return c == L'\u00C2' || c == L'\u00C3' || c == L'\u00E2' || c == L'\u00E3' || c == L'\u00F0';
    });
    if (!marker || text.size() > INT_MAX / 4 || std::none_of(text.begin(), text.end(), [](wchar_t c) { return c >= 0x80; }) ||
        std::any_of(text.begin(), text.end(), [](wchar_t c) { return c > 0x2122; })) // ™, the last character of Windows-1252
        return std::wstring(text);
    constexpr UINT kWindows1252 = 1252;
    const int length = static_cast<int>(text.size());
    BOOL lossy = FALSE;
    const int size = WideCharToMultiByte(kWindows1252, WC_NO_BEST_FIT_CHARS, text.data(), length, nullptr, 0, nullptr, &lossy);
    if (size <= 0 || lossy) return std::wstring(text);
    std::string bytes(static_cast<size_t>(size), '\0');
    if (WideCharToMultiByte(kWindows1252, WC_NO_BEST_FIT_CHARS, text.data(), length, bytes.data(), size, nullptr, &lossy) != size || lossy)
        return std::wstring(text);
    const int wide = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), size, nullptr, 0);
    if (wide <= 0) return std::wstring(text);
    std::wstring out(static_cast<size_t>(wide), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), size, out.data(), wide) != wide)
        return std::wstring(text);
    return out;
}

// Builds the comparison key in steps: compatibility decomposition (NFKD) and removal of the marks, recomposition (NFC),
// lowercase, then a per-character filter that keeps letters and digits and spells out the letters in FoldedLetter.
// The filter classifies the whole lowercase string in one GetStringTypeW call; the result arrays are indexed by UTF-16
// unit, so a supplementary character is looked up at its first unit and decided by IsSupplementaryLetter instead.
std::wstring FoldKey(std::wstring_view text) {
    const std::wstring decomposed = Normalize(NormalizationKD, text);
    std::wstring bare;
    bare.reserve(decomposed.size());
    for (size_t i = 0; i < decomposed.size();) {
        bool lone = false;
        const char32_t c = Next(decomposed, i, lone);
        if (!lone && !IsFoldedMark(c)) Append(bare, c);
    }
    const std::wstring lower = Lower(Normalize(NormalizationC, bare));
    if (lower.empty() || lower.size() > INT_MAX) return {};
    std::vector<WORD> kinds(lower.size()), marks(lower.size());
    const int length = static_cast<int>(lower.size());
    if (!GetStringTypeW(CT_CTYPE1, lower.data(), length, kinds.data()) || !GetStringTypeW(CT_CTYPE3, lower.data(), length, marks.data()))
        return lower;
    std::wstring key;
    key.reserve(lower.size());
    for (size_t i = 0; i < lower.size();) {
        const size_t at = i;
        bool lone = false;
        const char32_t c = Next(lower, i, lone);
        if (lone) continue;
        if (const wchar_t* folded = FoldedLetter(c)) key += folded;
        else if (IsSupplementaryLetter(c) || (c < 0x10000 && ((kinds[at] & (C1_ALPHA | C1_DIGIT)) || (marks[at] & (C3_NONSPACING | C3_VOWELMARK)))))
            Append(key, c);
    }
    return key;
}

std::vector<std::wstring> WordRuns(std::wstring_view text) {
    std::vector<std::wstring> runs;
    std::wstring run;
    for (size_t i = 0; i < text.size();) {
        bool lone = false;
        const char32_t c = Next(text, i, lone);
        if (!lone && IsWordCharacter(c)) Append(run, c);
        else if (!run.empty()) {
            runs.push_back(std::move(run));
            run.clear();
        }
    }
    if (!run.empty()) runs.push_back(std::move(run));
    return runs;
}

// One pass, so a decoded result is never decoded again (the semicolon must be within 12 characters of the ampersand,
// which bounds the work per ampersand). Numeric references accept at most 8 digits, so the value cannot overflow. A
// reference that cannot be used is kept as written, starting with its ampersand.
std::wstring DecodeEntities(std::wstring_view text, bool html) {
    std::wstring out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != L'&') {
            out += text[i];
            continue;
        }
        // A reference is short: looking further would make a text of '&' quadratic.
        const size_t window = text.substr(i + 1, 12).find(L';');
        const size_t semicolon = window == std::wstring_view::npos ? std::wstring_view::npos : i + 1 + window;
        char32_t value = 0;
        if (semicolon != std::wstring_view::npos) {
            const std::wstring_view body = text.substr(i + 1, semicolon - i - 1);
            if (!body.empty() && body.front() == L'#') {
                const bool hex = body.size() > 1 && (body[1] == L'x' || body[1] == L'X');
                const std::wstring_view digits = body.substr(hex ? 2 : 1);
                unsigned long long number = 0;
                bool valid = !digits.empty() && digits.size() <= 8;
                for (size_t k = 0; valid && k < digits.size(); ++k) {
                    const wchar_t d = digits[k];
                    const int digit = d >= L'0' && d <= L'9' ? d - L'0' : hex && d >= L'a' && d <= L'f' ? d - L'a' + 10
                                    : hex && d >= L'A' && d <= L'F' ? d - L'A' + 10 : -1;
                    if (digit < 0) valid = false;
                    else number = number * (hex ? 16 : 10) + static_cast<unsigned>(digit);
                }
                if (valid && number <= 0x10FFFF) {
                    value = static_cast<char32_t>(number);
                    if (html && value >= 0x80 && value <= 0x9F && kCp1252Controls[value - 0x80]) value = kCp1252Controls[value - 0x80];
                }
            } else value = EntityValue(body, html);
        }
        const bool usable = value != 0 && !(value >= 0xD800 && value <= 0xDFFF) && !IsNoncharacter(value) &&
                            (value >= 0x20 || value == L'\t' || value == L'\n' || value == L'\r');
        if (!usable) {
            out += L'&';
            continue;
        }
        Append(out, value);
        i = semicolon;
    }
    return out;
}

// ---- Encoding detection for DecodeBytes ----

namespace {

// MultiByteToWideChar in two calls (size, then conversion). Returns an empty string on failure, including invalid input
// when flags contains MB_ERR_INVALID_CHARS; that is how strict UTF-8 is tested.
std::wstring Convert(UINT page, DWORD flags, std::string_view part) {
    if (part.empty() || part.size() > INT_MAX) return {};
    const int length = MultiByteToWideChar(page, flags, part.data(), static_cast<int>(part.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(std::max(length, 0)), L'\0');
    if (length > 0) MultiByteToWideChar(page, flags, part.data(), static_cast<int>(part.size()), out.data(), length);
    return out;
}

// One guess of a detector: how sure it is (0..100) and the Windows code page it names.
struct Candidate {
    int confidence;
    UINT page;
};

// Code page of a character set that ICU names; 0 for the ones that Windows has no code page for. The ISO sets that
// Windows pages extend (Latin-1, Greek, Hebrew, Turkish) read as the Windows page, as browsers do.
UINT PageOfCharset(std::string_view name) {
    struct Known {
        std::string_view name;
        UINT page;
    };
    static constexpr Known known[] = {{"ISO-8859-1", 1252}, {"ISO-8859-2", 28592}, {"ISO-8859-5", 28595}, {"ISO-8859-6", 28596}, {"ISO-8859-7", 1253},
                                      {"ISO-8859-8", 1255},  {"ISO-8859-8-I", 1255}, {"ISO-8859-9", 1254}, {"KOI8-R", 20866}, {"Shift_JIS", 932},
                                      {"EUC-JP", 51932},     {"EUC-KR", 949},        {"GB18030", 54936},    {"Big5", 950},     {"IBM866", 866},
                                      {"IBM855", 855},       {"IBM852", 852},        {"IBM850", 850},       {"x-mac-cyrillic", 10007}};
    for (const Known& entry : known)
        if (entry.name == name) return entry.page;
    if (name.starts_with("windows-")) {
        const unsigned long page = std::strtoul(std::string(name.substr(8)).c_str(), nullptr, 10);
        if ((page >= 1250 && page <= 1258) || page == 874) return static_cast<UINT>(page);
    }
    return 0;
}

// The charset detector of ICU, from the icu.dll of Windows 10 (1903 and later): good at the Central European, Cyrillic,
// Greek, Hebrew, Arabic and CJK pages, and at short Western text.
// The ICU entry points are looked up once, at first use (a function-local static), because icu.dll only exists on newer
// Windows 10 builds; if any export is missing the detector is silently skipped. Error codes follow the ICU rule: zero or
// negative is success or a warning. At most the six best matches are read, and only those with confidence of 20 or more.
void AddIcuCandidates(std::string_view bytes, std::vector<Candidate>& found) {
    struct Api {
        using Open = void* (*)(int*);
        using Close = void (*)(void*);
        using SetText = void (*)(void*, const char*, int, int*);
        using DetectAll = void* const* (*)(void*, int*, int*);
        using GetName = const char* (*)(const void*, int*);
        using GetConfidence = int (*)(const void*, int*);
        Open open = nullptr;
        Close close = nullptr;
        SetText setText = nullptr;
        DetectAll detectAll = nullptr;
        GetName name = nullptr;
        GetConfidence confidence = nullptr;
        Api() {
            const HMODULE module = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!module) return;
            open = reinterpret_cast<Open>(GetProcAddress(module, "ucsdet_open"));
            close = reinterpret_cast<Close>(GetProcAddress(module, "ucsdet_close"));
            setText = reinterpret_cast<SetText>(GetProcAddress(module, "ucsdet_setText"));
            detectAll = reinterpret_cast<DetectAll>(GetProcAddress(module, "ucsdet_detectAll"));
            name = reinterpret_cast<GetName>(GetProcAddress(module, "ucsdet_getName"));
            confidence = reinterpret_cast<GetConfidence>(GetProcAddress(module, "ucsdet_getConfidence"));
        }
        bool Complete() const { return open && close && setText && detectAll && name && confidence; }
    };
    static const Api api;
    if (!api.Complete() || bytes.empty()) return;
    int status = 0;
    void* detector = api.open(&status);
    if (!detector) return;
    if (status <= 0) {
        api.setText(detector, bytes.data(), static_cast<int>(bytes.size()), &status);
        int count = 0;
        void* const* matches = status <= 0 ? api.detectAll(detector, &count, &status) : nullptr;
        for (int i = 0; matches && status <= 0 && i < count && i < 6; ++i) {
            int error = 0;
            const char* name = api.name(matches[i], &error);
            const int confidence = api.confidence(matches[i], &error);
            if (const UINT page = name ? PageOfCharset(name) : 0; page && confidence >= 20) found.push_back({confidence, page});
        }
    }
    api.close(detector);
}

// The detector of mlang, present in every Windows: wrong more often than ICU, but it knows the Baltic and Thai pages.
// Takes at most six guesses with confidence of 40 or more. The Unicode pages are ignored: DecodeBytes has already
// handled UTF-8 and UTF-16, so a Unicode answer here would only be a false positive on a legacy file. COM is initialized
// for the call (the thread may not have done it), and the detector is released before CoUninitialize.
void AddMlangCandidates(std::string_view bytes, std::vector<Candidate>& found) {
    if (bytes.empty()) return;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); // RPC_E_CHANGED_MODE: already usable
    {
        Microsoft::WRL::ComPtr<IMultiLanguage2> detector;
        DetectEncodingInfo info[6]{};
        INT count = 6, length = static_cast<INT>(bytes.size());
        if (SUCCEEDED(CoCreateInstance(__uuidof(CMultiLanguage), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&detector))) &&
            SUCCEEDED(detector->DetectInputCodepage(MLDETECTCP_NONE, 0, const_cast<char*>(bytes.data()), &length, info, &count))) {
            for (INT i = 0; i < count; ++i) {
                const UINT page = info[i].nCodePage;
                const bool unicode = page == CP_UTF7 || page == CP_UTF8 || page == 1200 || page == 1201 || page == 12000 || page == 12001 || page == 20127;
                if (info[i].nConfidence >= 40 && !unicode) found.push_back({std::min<int>(info[i].nConfidence, 100), page});
            }
        }
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
}

// The East Asian multi-byte pages: Shift-JIS, GBK, Korean, Big5, the EUC and ISO-2022 families and GB18030.
bool IsDoubleBytePage(UINT page) {
    return page == 932 || page == 936 || page == 949 || page == 950 || page == 20932 || page == 50220 || page == 50225 || page == 51932 || page == 51936 ||
           page == 51949 || page == 54936;
}

// Whether `decoded` reads as text. Windows converts any byte stream, so a wrong code page shows as what no text has:
// undefined bytes, control characters, private use, a Latin language made of accents (Hebrew, Arabic or Cyrillic read as
// Latin), Western text read as double-byte, a flood of half-width katakana (single-byte text read as Shift-JIS), kana in
// Chinese or Korean.
// The thresholds are heuristics tuned on real tag and subtitle files, applied to the first 64 KiB of decoded text:
// - more than 0.5 percent undefined, control or private-use characters rejects any page;
// - a double-byte page needs CJK letters to be at least half of all letters, half-width katakana to be at most a
//   quarter of the CJK count, and (for the Chinese and Korean pages) kana to be at most 2 percent of it;
// - a single-byte page is rejected when a text of 12 or more Latin letters is more than 70 percent accented.
bool Plausible(UINT page, std::wstring_view decoded) {
    decoded = decoded.substr(0, 1 << 16);
    if (decoded.empty()) return false;
    size_t bad = 0, latin = 0, accented = 0, cjk = 0, kana = 0, halfKana = 0, letters = 0;
    for (const wchar_t c : decoded) {
        if (c == 0xFFFD || (c >= 0x80 && c <= 0x9F) || (c >= 0xE000 && c <= 0xF8FF)) ++bad;
        else if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z')) ++latin, ++letters;
        else if ((c >= 0xC0 && c <= 0x24F && c != 0xD7 && c != 0xF7) || (c >= 0x1E00 && c <= 0x1EFF)) ++latin, ++accented, ++letters;
        else if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0xAC00 && c <= 0xD7AF)) ++cjk, ++letters;
        else if (c >= 0x3040 && c <= 0x30FF) ++cjk, ++kana, ++letters;
        else if (c >= 0xFF61 && c <= 0xFF9F) ++halfKana, ++letters;
        else if (c >= 0x370 && c < 0x2000) ++letters; // Greek, Cyrillic, Hebrew, Arabic, Thai...
    }
    if (bad * 200 > decoded.size()) return false;
    if (IsDoubleBytePage(page)) {
        if ((cjk + halfKana) * 2 < letters) return false;
        if (halfKana * 4 > cjk + halfKana) return false;
        const bool noKana = page == 936 || page == 949 || page == 950 || page == 51936 || page == 51949 || page == 54936 || page == 50225;
        return !(noKana && kana * 50 > cjk);
    }
    return !(latin >= 12 && accented * 100 > latin * 70);
}

// Text in a legacy code page that the content points to: the candidates of ICU and mlang by confidence, the first that
// reads as text; else the ANSI code page.
// Detection looks at the first 64 KiB only. Candidates are tried best first, each code page once, and the first one that
// is installed and gives plausible text wins; the ANSI code page is the last resort and is not checked.
std::wstring LegacyText(std::string_view bytes) {
    std::vector<Candidate> found;
    const std::string_view sample = bytes.substr(0, 1 << 16);
    AddIcuCandidates(sample, found);
    AddMlangCandidates(sample, found);
    std::stable_sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) { return a.confidence > b.confidence; });
    std::vector<UINT> tried;
    for (const Candidate& candidate : found) {
        if (std::find(tried.begin(), tried.end(), candidate.page) != tried.end() || !IsValidCodePage(candidate.page)) continue;
        tried.push_back(candidate.page);
        std::wstring decoded = Convert(candidate.page, 0, bytes);
        if (Plausible(candidate.page, decoded)) return decoded;
    }
    return Convert(CP_ACP, 0, bytes);
}

} // namespace

// Decision order: UTF-8 BOM, UTF-16 BOM, UTF-16 without BOM (detected by the NUL pattern), strict UTF-8, then LegacyText.
// Strict UTF-8 comes before any legacy guess because valid UTF-8 outside ASCII is almost never a legacy text by chance.
std::wstring DecodeBytes(std::string_view bytes) {
    if (bytes.empty() || bytes.size() > INT_MAX) return {};
    const auto at = [&](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    const size_t size = bytes.size();
    if (size >= 3 && at(0) == 0xEF && at(1) == 0xBB && at(2) == 0xBF) return Convert(CP_UTF8, 0, bytes.substr(3));
    enum { None, Little, Big } utf16 = None;
    size_t start = 0;
    if (size >= 2 && ((at(0) == 0xFF && at(1) == 0xFE) || (at(0) == 0xFE && at(1) == 0xFF))) {
        utf16 = at(0) == 0xFF ? Little : Big;
        start = 2;
    } else if (size >= 4 && size % 2 == 0) {
        // Without a BOM, text of Latin letters and digits in UTF-16 has a NUL in every other byte.
        // At least 40 percent of the pairs must have a NUL at one position and fewer than 5 percent at the other, which tells the byte order.
        const size_t pairs = std::min<size_t>(size / 2, 4096);
        size_t evenNul = 0, oddNul = 0;
        for (size_t i = 0; i < pairs; ++i) {
            evenNul += at(2 * i) == 0;
            oddNul += at(2 * i + 1) == 0;
        }
        if (oddNul * 10 >= pairs * 4 && evenNul * 20 < pairs) utf16 = Little;
        else if (evenNul * 10 >= pairs * 4 && oddNul * 20 < pairs) utf16 = Big;
    }
    if (utf16 != None) {
        std::wstring wide;
        wide.reserve((size - start) / 2);
        for (size_t i = start; i + 1 < size; i += 2)
            wide += static_cast<wchar_t>(utf16 == Little ? at(i) | (at(i + 1) << 8) : (at(i) << 8) | at(i + 1));
        std::wstring repaired;
        repaired.reserve(wide.size());
        for (size_t i = 0; i < wide.size();) {
            bool lone = false;
            const char32_t c = Next(wide, i, lone);
            Append(repaired, lone ? 0xFFFD : c);
        }
        return repaired;
    }
    if (std::wstring strict = Convert(CP_UTF8, MB_ERR_INVALID_CHARS, bytes); !strict.empty()) return strict;
    return LegacyText(bytes);
}

// Like WordRuns but split on whitespace only: punctuation stays inside the word. Lone surrogates are dropped.
std::vector<std::wstring> Words(std::wstring_view text) {
    std::vector<std::wstring> words;
    std::wstring word;
    for (size_t i = 0; i < text.size();) {
        bool lone = false;
        const char32_t c = Next(text, i, lone);
        if (IsSpace(c)) {
            if (!word.empty()) words.push_back(std::move(word));
            word.clear();
        } else if (!lone) Append(word, c);
    }
    if (!word.empty()) words.push_back(std::move(word));
    return words;
}

// FindNLSStringEx returns -1 both when the part is absent and when it fails, so the last error is cleared first and read
// afterwards to tell the two apart. On failure (old Windows that refuses the flags) a plain lowercase search is used.
bool Contains(std::wstring_view text, std::wstring_view part) {
    if (part.empty()) return true;
    if (text.empty() || text.size() > INT_MAX || part.size() > INT_MAX) return false;
    SetLastError(ERROR_SUCCESS);
    const int found = FindNLSStringEx(LOCALE_NAME_USER_DEFAULT, FIND_FROMSTART | LINGUISTIC_IGNORECASE | LINGUISTIC_IGNOREDIACRITIC |
                                      NORM_IGNOREWIDTH, text.data(), static_cast<int>(text.size()), part.data(),
                                      static_cast<int>(part.size()), nullptr, nullptr, nullptr, 0);
    if (found >= 0) return true;
    if (GetLastError() == ERROR_SUCCESS) return false;
    return Lower(text).find(Lower(part)) != std::wstring::npos; // flags refused by an old system
}

// SORT_DIGITSASNUMBERS sorts Track 2 before Track 10. When Windows cannot compare (or the text is too long for an int
// length), the code unit order is used so that the result is still a consistent total order.
int CompareNames(std::wstring_view a, std::wstring_view b) {
    if (a.size() <= INT_MAX && b.size() <= INT_MAX) {
        const int order = CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS, a.data(),
                                          static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), nullptr, nullptr, 0);
        if (order == CSTR_LESS_THAN) return -1;
        if (order == CSTR_GREATER_THAN) return 1;
    }
    return a < b ? -1 : a > b ? 1 : 0;
}

} // namespace maximus_studio::text
