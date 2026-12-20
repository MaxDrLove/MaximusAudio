#pragma once
// Unicode text typed, pasted or received from services: normalization, cleanup of search text, matching keys and
// sorting. Windows NLS does the work (NormalizeString, LCMapStringEx, FindNLSStringEx, CompareStringEx), so the
// results follow the Unicode tables of the system.
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::text {

bool IsWellFormed(std::wstring_view text); // UTF-16 without a lone surrogate
// Canonical composition (NFC). Lone surrogates and noncharacters (U+FFFE, U+FDD0..) are dropped first, since Windows
// refuses them; the text comes back unchanged if Windows refuses it anyway.
std::wstring Nfc(std::wstring_view text);
bool IsSpace(char32_t c);     // Unicode White_Space: tab, line breaks, NBSP, ideographic space, U+2000..U+200A...
bool IsInvisible(char32_t c); // C0/C1 controls and format characters that hide or reorder text (ZWSP, BOM, bidi, SHY)
bool IsIdeographic(char32_t c); // Han, Kana, Hangul, Yi: a single character is already a word

// Search text as typed or pasted: lone surrogates and invisible characters removed, every run of Unicode spaces made one
// space, trimmed, then NFC. ZWJ and ZWNJ stay (emoji sequences, Persian and Indic spelling); so do variation selectors.
std::wstring CleanQuery(std::wstring_view text);
size_t CodePoints(std::wstring_view text);
// Characters as the user sees them (extended grapheme clusters, simplified): combining marks, variation selectors,
// emoji modifiers and tags, ZWJ sequences, Hangul jamo, flag pairs and CR LF count with their base.
size_t Graphemes(std::wstring_view text);
char32_t FirstCodePoint(std::wstring_view text); // 0 if empty

std::wstring Lower(std::wstring_view text); // full Unicode lowercase (invariant, linguistic casing)
// Repairs UTF-8 read as Windows-1252 (or Latin-1) when common mojibake markers are present and the bytes are valid UTF-8:
// "BeyoncÃ©" → "Beyoncé", "â€™" → "’". Ordinary Latin text without these markers is left unchanged.
std::wstring RepairMojibake(std::wstring_view text);
// Matching key: compatibility decomposition (fullwidth and ligatures fold too), Latin, Greek, Cyrillic, Hebrew and Arabic
// diacritics removed, letters without a decomposition folded (ø→o, æ→ae, ß→ss, ł→l, đ→d, þ→th, œ→oe, ı→i), recomposed,
// lowercase, and only letters and digits kept (emoji and other symbols dropped): "RØDE NTH-100" → "rodenth100",
// "Ｓｏｎｙ" → "sony", "𝐒𝐨𝐧𝐲 🎧" → "sony".
std::wstring FoldKey(std::wstring_view text);
std::vector<std::wstring> Words(std::wstring_view text); // split on Unicode spaces; empty words dropped
// Runs of letters, digits and the marks that follow them, as written (no folding): "Télé-Québec HD" gives "Télé",
// "Québec" and "HD". Supplementary-plane letters (CJK extensions...) count as letters.
std::vector<std::wstring> WordRuns(std::wstring_view text);
// Replaces character references: &#39; &#x4E2D; &#x1F600; and the five predefined XML names; with `html` also the HTML
// Latin-1 names (&eacute;), the usual punctuation (&hellip; &ndash; &rsquo;...), and numeric references U+0080..U+009F
// read as Windows-1252. One pass ("&amp;lt;" gives "&lt;"); a reference that is unknown, unterminated or that names a
// control, a surrogate or a noncharacter is left as written.
std::wstring DecodeEntities(std::wstring_view text, bool html);
// Text of a file whose encoding is not known: UTF-8 or UTF-16 with a byte order mark, UTF-16 without one (a NUL in every
// other byte), strict UTF-8 (ASCII included); else the legacy code page that the bytes point to (the detectors of ICU and
// mlang, each guess checked against the text it gives: Windows-1250 Polish, Windows-1251 Russian, Windows-1255 Hebrew,
// Windows-1256 Arabic, Shift-JIS, GBK, Big5, EUC-KR...), else the ANSI code page. A lone surrogate of a UTF-16 file
// becomes U+FFFD.
std::wstring DecodeBytes(std::string_view bytes);
// `part` found in `text`, ignoring case, diacritics, character width and the normalization form (linguistic search of
// the user locale). An empty `part` is always found.
bool Contains(std::wstring_view text, std::wstring_view part);
// Order of the user locale, digits read as numbers, case ignored; ties broken by code units so the order is total.
int CompareNames(std::wstring_view a, std::wstring_view b);

} // namespace maximus_studio::text
