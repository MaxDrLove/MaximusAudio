// Implementation of the ICY (Shoutcast/Icecast) metadata parser declared in IcyMetadata.h: frames the metadata block
// inside the interleaved audio stream and extracts a clean display title from it. Stateless and thread-agnostic.
#include "IcyMetadata.h"

#include <windows.h>

#include <cwctype>

namespace maximus_studio::net {
namespace {

// Servers do not declare the charset of the title: try strict UTF-8 first (MB_ERR_INVALID_CHARS rejects bad
// sequences), then fall back to Windows-1252, which accepts every byte, so older stations still show readable text.
std::wstring Decode(std::string_view text) {
    for (const UINT page : {static_cast<UINT>(CP_UTF8), 1252u}) {
        const DWORD flags = page == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
        const int size = static_cast<int>(text.size());
        const int length = MultiByteToWideChar(page, flags, text.data(), size, nullptr, 0);
        if (length <= 0) continue;
        std::wstring out(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(page, flags, text.data(), size, out.data(), length);
        return out;
    }
    return {};
}

} // namespace

// Layout: [metaint audio bytes][1 length byte N][N*16 metadata bytes]. A zero N means no change since the last block.
// Only the first block is looked at; the caller keeps appending stream bytes until the result is Complete.
IcyRead ReadIcyBlock(std::string_view stream, size_t metaint, std::string& block) {
    block.clear();
    if (metaint == 0 || stream.size() <= metaint) return IcyRead::NeedMore;
    const size_t length = static_cast<unsigned char>(stream[metaint]) * 16u;
    if (stream.size() < metaint + 1 + length) return IcyRead::NeedMore;
    block.assign(stream.substr(metaint + 1, length));
    // The block is zero-padded up to a multiple of 16 bytes; drop the padding.
    while (!block.empty() && block.back() == '\0') block.pop_back();
    return IcyRead::Complete;
}

// Extracts the StreamTitle field and normalises whitespace: control characters and runs of spaces collapse to a single
// space and trailing spaces are removed, so the result can go straight to the UI.
std::wstring IcyTitle(std::string_view block) {
    constexpr std::string_view kKey = "StreamTitle='";
    const size_t start = block.find(kKey);
    if (start == std::string_view::npos) return {};
    std::string_view value = block.substr(start + kKey.size());
    // The value may hold apostrophes ("Don't Stop"): it ends at the first "';".
    if (const size_t end = value.find("';"); end != std::string_view::npos) value = value.substr(0, end);
    else {
        value = value.substr(0, value.find('\0'));
        if (!value.empty() && value.back() == '\'') value.remove_suffix(1);
    }
    std::wstring title;
    for (const wchar_t c : Decode(value)) {
        if (std::iswcntrl(c) || std::iswspace(c)) {
            if (!title.empty() && title.back() != L' ') title += L' ';
        } else title += c;
    }
    while (!title.empty() && title.back() == L' ') title.pop_back();
    return title;
}

} // namespace maximus_studio::net
