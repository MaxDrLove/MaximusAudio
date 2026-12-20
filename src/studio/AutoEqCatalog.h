#pragma once
// Reader of the text tables embedded in the executable as RCDATA resources: the Auto EQ catalog targets (AutoEqPage.cpp)
// and the headphone presets (HeadphonePresets.cpp). Each resource is plain text, one entry per line: a name, a tab,
// then the payload fields (themselves tab separated). Used on the UI thread; the resource data is read-only.
#include <windows.h>
#include <algorithm>
#include <string>
#include <string_view>

namespace maximus_studio::pages {

// Catalog rows live in the module for the process lifetime; defer decoding their numeric payload until selected.
// Calls visit(name, fields) for each row of the RCDATA resource. A malformed row (no name, no payload, no tab) or an
// empty resource gives ERROR_INVALID_DATA, and so does a visitor that returns false, which stops the walk.
// Lines may end in CRLF or LF; the last line needs no terminator. The views point into the resource, not copies.
template<typename Visit>
LSTATUS ReadAutoEqRows(int resource, Visit visit) {
    const HMODULE module = GetModuleHandleW(nullptr);
    const HRSRC found = FindResourceW(module, MAKEINTRESOURCEW(resource), RT_RCDATA);
    if (!found) return GetLastError();
    const HGLOBAL loaded = LoadResource(module, found);
    if (!loaded) return GetLastError();
    const auto* bytes = static_cast<const char*>(LockResource(loaded));
    if (!bytes) return ERROR_INVALID_DATA;
    std::string_view data(bytes, SizeofResource(module, found));
    if (data.empty()) return ERROR_INVALID_DATA;
    while (!data.empty()) {
        const size_t end = data.find('\n');
        auto row = data.substr(0, end);
        if (row.ends_with('\r')) row.remove_suffix(1);
        const size_t tab = row.find('\t');
        if (!tab || tab == row.npos || tab + 1 == row.size() || !visit(row.substr(0, tab), row.substr(tab + 1)))
            return ERROR_INVALID_DATA;
        data.remove_prefix(end == data.npos ? data.size() : end + 1);
    }
    return ERROR_SUCCESS;
}

// Turns a tab separated payload into one field per line, the form the list controls and the parsers expect.
inline std::string CatalogLines(std::string_view fields) {
    std::string lines(fields);
    std::replace(lines.begin(), lines.end(), '\t', '\n');
    return lines;
}
}
