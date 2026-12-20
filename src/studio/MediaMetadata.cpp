// Implementation of TrackFromTitle (see MediaMetadata.h). Titles on video sites are free text, so this is a best-effort
// cleanup: split on the first spaced dash, fall back to the channel name, and strip marketing tags in brackets.
#include "MediaMetadata.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>

namespace maximus_studio::media {
namespace {

// Whitespace trimming on a view (no allocation); the result points into the same buffer as the input.
std::wstring_view Trim(std::wstring_view text) {
    while (!text.empty() && std::iswspace(text.front())) text.remove_prefix(1);
    while (!text.empty() && std::iswspace(text.back())) text.remove_suffix(1);
    return text;
}

// Case-insensitive suffix test using the ordinal comparison, which does not depend on the user locale.
bool EndsWithNoCase(std::wstring_view text, std::wstring_view suffix) {
    return text.size() >= suffix.size() &&
           CompareStringOrdinal(text.data() + text.size() - suffix.size(), static_cast<int>(suffix.size()),
                                suffix.data(), static_cast<int>(suffix.size()), TRUE) == CSTR_EQUAL;
}

} // namespace

// Steps: 1) split the title at the first spaced hyphen, en dash (U+2013) or em dash (U+2014); the separator must have
// text before it. 2) With no separator, use the uploader name, minus the auto-generated suffixes YouTube adds to
// music channels. 3) Remove a trailing parenthesised or bracketed tag when it looks like video marketing text.
TrackTitle TrackFromTitle(std::wstring_view title, std::wstring_view author) {
    title = Trim(title);
    std::wstring_view artist;
    for (const std::wstring_view separator : {L" - ", L" \u2013 ", L" \u2014 "}) {
        if (const size_t at = title.find(separator); at != std::wstring_view::npos && at > 0) {
            artist = Trim(title.substr(0, at));
            title = Trim(title.substr(at + separator.size()));
            break;
        }
    }
    if (artist.empty()) {
        artist = Trim(author);
        for (const std::wstring_view suffix : {L" - Topic", L"VEVO"})
            if (EndsWithNoCase(artist, suffix)) artist = Trim(artist.substr(0, artist.size() - suffix.size()));
    }
    // Video tags dropped from the title: (Official Video), [Official Music Video], (Lyrics)...
    for (const std::wstring_view open : {L" (", L" ["}) {
        const size_t at = title.find(open);
        if (at == std::wstring_view::npos) continue;
        std::wstring lower(title.substr(at));
        std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        if (lower.find(L"official") != std::wstring::npos || lower.find(L"video") != std::wstring::npos ||
            lower.find(L"lyric") != std::wstring::npos || lower.find(L"audio") != std::wstring::npos)
            title = Trim(title.substr(0, at));
    }
    return {std::wstring(artist), std::wstring(title)};
}

} // namespace maximus_studio::media
