#include "MediaTags.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <type_traits>
#include <utility>

#include <aifffile.h>
#include <apefile.h>
#include <apetag.h>
#include <asfattribute.h>
#include <asffile.h>
#include <asftag.h>
#include <attachedpictureframe.h>
#include <dsdifffile.h>
#include <dsffile.h>
#include <flacfile.h>
#include <id3v1tag.h>
#include <id3v2tag.h>
#include <infotag.h>
#include <matroskafile.h>
#include <matroskatag.h>
#include <mp4file.h>
#include <mp4item.h>
#include <mp4itemfactory.h>
#include <mp4tag.h>
#include <mpcfile.h>
#include <mpegfile.h>
#include <oggflacfile.h>
#include <opusfile.h>
#include <speexfile.h>
#include <tbytevector.h>
#include <tfile.h>
#include <tiostream.h>
#include <tpropertymap.h>
#include <tstringlist.h>
#include <trueaudiofile.h>
#include <tvariant.h>
#include <vorbisfile.h>
#include <wavfile.h>
#include <wavpackfile.h>
#include <xiphcomment.h>

// Observed behaviour of TagLib 2.3.2 through this engine (tests\TagsTest.cpp --map prints it for every sample).
//
// Fields are TagLib properties with upper-case names. Names that normalize differently (not 1-64 printable ASCII, '=' or
// '~') are hidden: Read does not return them and Write leaves them in the file. A name a format refuses is reported in
// WriteResult::rejected and the field keeps its previous value.
//   ID3v2         MP3, WAV ("id3 " chunk), AIFF, DSF, DSDIFF, TTA: standard fields in their frames, any other name in a TXXX
//                 frame (description = name, several values in one frame); PRIV, UFID, GEOB, CHAP and POPM stay untouched.
//                 A new tag is v2.4; an existing v2.2 or v2.3 tag is written as v2.3 unless the content needs v2.4
//                 (several values per frame, dates v2.3 cannot hold).
//   ID3v1         an existing tag repeats TITLE, ARTIST, ALBUM, COMMENT, GENRE, DATE and TRACKNUMBER (first value, Latin-1
//                 with '?' for other characters, cut by TagLib to 30 characters); it is never created.
//   Xiph          FLAC, Ogg Vorbis, Opus, Speex, Ogg FLAC: any name as a comment. METADATA_BLOCK_PICTURE and COVERART
//                 are reserved for pictures and rejected. A FLAC without a Vorbis comment block is written through
//                 SaveFlac (TagLib drops DATE and TRACKNUMBER then).
//   MP4           standard names in their atoms (trkn, disk, tmpo take numbers only), other names in
//                 "----:com.apple.iTunes:NAME" atoms; names with ':' are rejected; unknown atoms stay untouched.
//   APEv2         WavPack, Monkey's Audio, Musepack, MP3 with an APE tag: names of 2-255 printable ASCII; A, TAG, ID3,
//                 OggS and COVER ART* are rejected; ALBUM ARTIST, YEAR, TRACK and DISC are aliases of ALBUMARTIST, DATE,
//                 TRACKNUMBER and DISCNUMBER.
//   ASF/WMA       standard names in the WM/ attributes, any other name as an attribute of its own; TITLE, ARTIST, COMMENT
//                 and COPYRIGHT are single strings (several values are joined; longer than 32766 characters: rejected);
//                 the order of the values of a field is not kept.
//   RIFF INFO     WAV: one value of the common fields; when INFO cannot hold everything, or there are pictures, the fields
//                 also go to an "id3 " chunk. bext, iXML and the other chunks stay untouched.
//   Matroska      MKA, MKV, WEBM: simple tags; ENCODER is stored as ENCODEDBY and reported as rejected.
//
// Pictures: ID3v2 APIC (all types, description), FLAC PICTURE blocks and Ogg METADATA_BLOCK_PICTURE (all types), MP4 covr
// (JPEG, PNG, GIF and BMP, no type or description: WebP is rejected as "PICTURE n"), APE "Cover Art (Front)" and
// "Cover Art (Back)" (two pictures, the type is lost, the description is kept), ASF WM/Picture, Matroska attachments (the
// type travels in the file name). A picture of a kind the engine does not identify is accepted only when the file holds
// the same bytes already.

namespace maximus_studio::tags {

namespace {

struct Error {
    Status status;
    std::wstring detail;
};

[[noreturn]] void Throw(Status status, std::wstring detail) { throw Error{status, std::move(detail)}; }

bool IsHighSurrogate(wchar_t c) { return c >= 0xD800 && c <= 0xDBFF; }
bool IsLowSurrogate(wchar_t c) { return c >= 0xDC00 && c <= 0xDFFF; }
wchar_t AsciiUpper(wchar_t c) { return c >= L'a' && c <= L'z' ? static_cast<wchar_t>(c - 32) : c; }
wchar_t AsciiLower(wchar_t c) { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + 32) : c; }

bool EqualsNoCase(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](wchar_t x, wchar_t y) { return AsciiLower(x) == AsciiLower(y); });
}

std::wstring Upper(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& c : out) {
        c = AsciiUpper(c);
    }
    return out;
}

std::wstring Widen(const std::string& s) {
    std::wstring out;
    out.reserve(s.size());
    for (const char c : s) {
        out += static_cast<wchar_t>(static_cast<unsigned char>(c));
    }
    return out;
}

// No NUL (a separator in most tag formats), no lone surrogate (TagLib clears a string it cannot encode), no leading
// byte order mark (an ID3 text frame would swallow it).
std::wstring CleanText(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c == L'\0') {
            continue;
        }
        if (IsHighSurrogate(c) && i + 1 < text.size() && IsLowSurrogate(text[i + 1])) {
            out += c;
            out += text[++i];
        } else if (IsHighSurrogate(c) || IsLowSurrogate(c)) {
            out += L'\uFFFD';
        } else {
            out += c;
        }
    }
    size_t lead = 0;
    while (lead < out.size() && (out[lead] == 0xFEFF || out[lead] == 0xFFFE)) {
        ++lead;
    }
    out.erase(0, lead);
    return out;
}

std::wstring FromTag(const TagLib::String& s) { return CleanText(s.toWString()); }

const std::array<const wchar_t*, 21> kPictureTypes = {
    L"Other", L"File Icon", L"Other File Icon", L"Front Cover", L"Back Cover", L"Leaflet Page", L"Media",
    L"Lead Artist", L"Artist", L"Conductor", L"Band", L"Composer", L"Lyricist", L"Recording Location",
    L"During Recording", L"During Performance", L"Movie Screen Capture", L"Coloured Fish", L"Illustration",
    L"Band Logo", L"Publisher Logo"};

std::wstring CanonicalPictureType(std::wstring_view type) {
    size_t b = 0;
    size_t e = type.size();
    while (b < e && type[b] <= L' ') {
        ++b;
    }
    while (e > b && type[e - 1] <= L' ') {
        --e;
    }
    type = type.substr(b, e - b);
    if (type.empty()) {
        return L"Front Cover";
    }
    for (const wchar_t* name : kPictureTypes) {
        if (EqualsNoCase(type, name)) {
            return name;
        }
    }
    return L"Other";
}

enum class ImageKind { None, Jpeg, Png, Gif, Bmp, Webp };

struct ImageInfo {
    ImageKind kind = ImageKind::None;
    int width = 0;
    int height = 0;
    int depth = 0;  // bits per pixel
    int colors = 0; // palette size of indexed images
};

unsigned Be16(const std::uint8_t* p) { return (static_cast<unsigned>(p[0]) << 8) | p[1]; }
unsigned Le16(const std::uint8_t* p) { return (static_cast<unsigned>(p[1]) << 8) | p[0]; }
std::uint32_t Be32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
}
std::uint32_t Le32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[3]) << 24) | (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[1]) << 8) | p[0];
}
std::uint64_t Be64(const std::uint8_t* p) { return (static_cast<std::uint64_t>(Be32(p)) << 32) | Be32(p + 4); }
std::uint64_t Le64(const std::uint8_t* p) { return (static_cast<std::uint64_t>(Le32(p + 4)) << 32) | Le32(p); }

bool Tag4(const std::uint8_t* p, const char* tag) { return std::memcmp(p, tag, 4) == 0; }

void JpegInfo(const std::uint8_t* p, size_t n, ImageInfo& info) {
    size_t i = 2;
    while (i + 3 < n) {
        if (p[i] != 0xFF) {
            ++i;
            continue;
        }
        const std::uint8_t marker = p[i + 1];
        if (marker == 0xFF) {
            ++i;
            continue;
        }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            i += 2;
            continue;
        }
        if (marker == 0xD9) {
            return;
        }
        const size_t length = Be16(p + i + 2);
        if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
            if (i + 9 < n) {
                info.height = static_cast<int>(Be16(p + i + 5));
                info.width = static_cast<int>(Be16(p + i + 7));
                info.depth = static_cast<int>(p[i + 4]) * static_cast<int>(p[i + 9]);
            }
            return;
        }
        if (length < 2) {
            return;
        }
        i += 2 + length;
    }
}

void PngInfo(const std::uint8_t* p, size_t n, ImageInfo& info) {
    info.width = static_cast<int>(std::min<std::uint32_t>(Be32(p + 16), 1u << 30));
    info.height = static_cast<int>(std::min<std::uint32_t>(Be32(p + 20), 1u << 30));
    const int bits = p[24];
    switch (p[25]) {
    case 0: info.depth = bits; break;
    case 2: info.depth = bits * 3; break;
    case 3: info.depth = bits; break;
    case 4: info.depth = bits * 2; break;
    default: info.depth = bits * 4; break;
    }
    size_t at = 8;
    while (at + 12 <= n) {
        const size_t length = Be32(p + at);
        if (Tag4(p + at + 4, "PLTE")) {
            info.colors = static_cast<int>(length / 3);
            return;
        }
        if (Tag4(p + at + 4, "IDAT") || length > n) {
            return;
        }
        at += 12 + length;
    }
}

ImageInfo SniffImage(const std::uint8_t* p, size_t n) {
    ImageInfo info;
    if (n >= 3 && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) {
        info.kind = ImageKind::Jpeg;
        JpegInfo(p, n, info);
    } else if (n >= 33 && std::memcmp(p, "\x89PNG\r\n\x1a\n", 8) == 0 && Tag4(p + 12, "IHDR")) {
        info.kind = ImageKind::Png;
        PngInfo(p, n, info);
    } else if (n >= 13 && (std::memcmp(p, "GIF87a", 6) == 0 || std::memcmp(p, "GIF89a", 6) == 0)) {
        info.kind = ImageKind::Gif;
        info.width = static_cast<int>(Le16(p + 6));
        info.height = static_cast<int>(Le16(p + 8));
        info.depth = 8;
        if (p[10] & 0x80) {
            info.colors = 1 << ((p[10] & 7) + 1);
        }
    } else if (n >= 30 && p[0] == 'B' && p[1] == 'M') {
        const std::uint32_t dib = Le32(p + 14);
        if (dib == 12) {
            info.kind = ImageKind::Bmp;
            info.width = static_cast<int>(Le16(p + 18));
            info.height = static_cast<int>(Le16(p + 20));
            info.depth = static_cast<int>(Le16(p + 24));
        } else if (dib == 40 || dib == 52 || dib == 56 || dib == 64 || dib == 108 || dib == 124) {
            info.kind = ImageKind::Bmp;
            const std::int32_t w = static_cast<std::int32_t>(Le32(p + 18));
            const std::int32_t h = static_cast<std::int32_t>(Le32(p + 22));
            info.width = w < 0 ? 0 : w;
            info.height = h < 0 ? (h == INT32_MIN ? 0 : -h) : h;
            info.depth = static_cast<int>(Le16(p + 28));
        }
    } else if (n >= 30 && Tag4(p, "RIFF") && Tag4(p + 8, "WEBP")) {
        info.kind = ImageKind::Webp;
        info.depth = 24;
        if (Tag4(p + 12, "VP8 ") && p[23] == 0x9D && p[24] == 0x01 && p[25] == 0x2A) {
            info.width = static_cast<int>(Le16(p + 26) & 0x3FFF);
            info.height = static_cast<int>(Le16(p + 28) & 0x3FFF);
        } else if (Tag4(p + 12, "VP8L") && p[20] == 0x2F) {
            const std::uint32_t bits = Le32(p + 21);
            info.width = static_cast<int>((bits & 0x3FFF) + 1);
            info.height = static_cast<int>(((bits >> 14) & 0x3FFF) + 1);
            info.depth = 32;
        } else if (Tag4(p + 12, "VP8X")) {
            info.width = static_cast<int>((p[24] | (p[25] << 8) | (p[26] << 16)) + 1);
            info.height = static_cast<int>((p[27] | (p[28] << 8) | (p[29] << 16)) + 1);
            info.depth = (p[20] & 0x10) ? 32 : 24;
        }
    }
    return info;
}

ImageInfo SniffImage(const std::vector<std::uint8_t>& data) { return SniffImage(data.data(), data.size()); }

const wchar_t* MimeOf(ImageKind kind) {
    switch (kind) {
    case ImageKind::Jpeg: return L"image/jpeg";
    case ImageKind::Png: return L"image/png";
    case ImageKind::Gif: return L"image/gif";
    case ImageKind::Bmp: return L"image/bmp";
    case ImageKind::Webp: return L"image/webp";
    default: return L"";
    }
}

std::wstring Extension(const std::filesystem::path& path) {
    std::wstring ext = path.extension().wstring();
    if (!ext.empty() && ext.front() == L'.') {
        ext.erase(0, 1);
    }
    for (wchar_t& c : ext) {
        c = AsciiLower(c);
    }
    return ext;
}

bool KnownExtension(const std::wstring& ext) {
    static const std::set<std::wstring> known = {
        L"mp3", L"mp2", L"mp1", L"mpa", L"aac", L"flac", L"ogg", L"oga", L"opus", L"spx", L"m4a", L"m4b", L"m4p",
        L"m4r", L"m4v", L"mp4", L"3g2", L"3gp", L"wma", L"wmv", L"asf", L"wav", L"wave", L"aif", L"aiff", L"afc",
        L"aifc", L"ape", L"wv", L"mpc", L"mp+", L"mpp", L"tta", L"dsf", L"dff", L"dsdiff", L"mka", L"mkv", L"webm"};
    return known.count(ext) != 0;
}

} // namespace

const std::vector<std::wstring>& StandardFields() {
    static const std::vector<std::wstring> fields = {
        L"TITLE", L"SUBTITLE", L"ARTIST", L"ALBUM", L"ALBUMARTIST", L"TRACKNUMBER", L"DISCNUMBER", L"DATE",
        L"GENRE", L"COMMENT", L"COMPOSER", L"LYRICIST", L"CONDUCTOR", L"PERFORMER", L"LYRICS", L"BPM",
        L"COPYRIGHT", L"LABEL", L"ISRC", L"GROUPING", L"COMPILATION", L"LANGUAGE", L"MOOD", L"ORIGINALDATE",
        L"REMIXER", L"WORK", L"MOVEMENTNAME", L"MOVEMENTNUMBER", L"MOVEMENTTOTAL", L"DISCSUBTITLE", L"MEDIA",
        L"CATALOGNUMBER", L"BARCODE", L"ASIN", L"INITIALKEY", L"TITLESORT", L"ALBUMSORT", L"ARTISTSORT",
        L"ALBUMARTISTSORT", L"COMPOSERSORT", L"ENCODEDBY", L"ENCODING"};
    return fields;
}

std::wstring NormalizeFieldName(std::wstring_view name) {
    size_t b = 0;
    size_t e = name.size();
    while (b < e && (name[b] <= L' ' || name[b] == 0xA0)) {
        ++b;
    }
    while (e > b && (name[e - 1] <= L' ' || name[e - 1] == 0xA0)) {
        --e;
    }
    if (e == b || e - b > 64) {
        return {};
    }
    std::wstring out;
    out.reserve(e - b);
    for (size_t i = b; i < e; ++i) {
        const wchar_t c = name[i];
        if (c < 0x20 || c > 0x7D || c == L'=') {
            return {};
        }
        out += AsciiUpper(c);
    }
    return out;
}

bool IsStandardField(std::wstring_view name) {
    const std::wstring normalized = NormalizeFieldName(name);
    const auto& fields = StandardFields();
    return !normalized.empty() && std::find(fields.begin(), fields.end(), normalized) != fields.end();
}

bool Supports(const std::filesystem::path& path) { return KnownExtension(Extension(path)); }

std::wstring ImageMimeType(const std::vector<std::uint8_t>& data) { return MimeOf(SniffImage(data).kind); }

namespace {

constexpr size_t kReadAhead = 64u * 1024;
constexpr size_t kMaxBlock = 256u << 20;
constexpr size_t kCopyChunk = 1u << 20;

class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE handle) : handle_(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            Close();
            handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
        }
        return *this;
    }
    ~Handle() { Close(); }
    bool valid() const { return handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr; }
    HANDLE get() const { return handle_; }
    void Close() {
        if (valid()) {
            CloseHandle(handle_);
        }
        handle_ = INVALID_HANDLE_VALUE;
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

std::wstring Win32Text(const wchar_t* what, DWORD error) {
    std::wstring text = std::wstring(what) + L": error " + std::to_wstring(error);
    wchar_t buffer[256] = {};
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error,
                                   MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), buffer, 256, nullptr);
    if (n > 0) {
        std::wstring message(buffer, n);
        while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n' || message.back() == L' ')) {
            message.pop_back();
        }
        text += L" (" + message + L")";
    }
    return text;
}

bool IsAbsentError(DWORD e) {
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME || e == ERROR_BAD_NETPATH ||
           e == ERROR_BAD_NET_NAME || e == ERROR_INVALID_DRIVE || e == ERROR_DIRECTORY || e == ERROR_BAD_PATHNAME ||
           e == ERROR_NO_MORE_FILES || e == ERROR_NOT_READY || e == ERROR_DEV_NOT_EXIST;
}

bool IsSharingError(DWORD e) { return e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION; }

Status OpenFailure(DWORD e, bool writable) {
    if (IsAbsentError(e)) {
        return Status::NotFound;
    }
    if (IsSharingError(e)) {
        return Status::InUse;
    }
    if (writable && (e == ERROR_ACCESS_DENIED || e == ERROR_WRITE_PROTECT)) {
        return Status::ReadOnly;
    }
    return writable ? Status::Failed : Status::Unreadable;
}

// Absolute path, with the \\?\ prefix when it is long: such paths (and the temporary names derived from them) work
// whatever the system long path setting.
std::wstring FullPath(const std::filesystem::path& path) {
    const std::wstring input = path.native();
    if (input.empty()) {
        Throw(Status::NotFound, L"empty path");
    }
    DWORD n = GetFullPathNameW(input.c_str(), 0, nullptr, nullptr);
    if (n == 0) {
        Throw(Status::NotFound, Win32Text(L"GetFullPathName", GetLastError()));
    }
    std::wstring full(n, L'\0');
    n = GetFullPathNameW(input.c_str(), n, full.data(), nullptr);
    if (n == 0 || n >= full.size()) {
        Throw(Status::NotFound, Win32Text(L"GetFullPathName", GetLastError()));
    }
    full.resize(n);
    if (full.size() >= 230 && full.rfind(L"\\\\?\\", 0) != 0 && full.rfind(L"\\\\.\\", 0) != 0) {
        full = full.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC\\" + full.substr(2) : L"\\\\?\\" + full;
    }
    return full;
}

class FileStream final : public TagLib::IOStream {
public:
    enum class Access {
        Read,      // shares everything
        Exclusive, // read and write, nobody else
        Shared,    // read and write, others may read
    };

    FileStream(const std::wstring& path, Access access) : path_(path), writable_(access != Access::Read) {
        const DWORD desired = GENERIC_READ | (writable_ ? GENERIC_WRITE : 0);
        const DWORD share = access == Access::Read ? (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
                            : access == Access::Shared ? FILE_SHARE_READ
                                                       : 0;
        handle_ = Handle(CreateFileW(path_.c_str(), desired, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!handle_.valid()) {
            const DWORD e = GetLastError();
            Throw(OpenFailure(e, writable_), Win32Text(L"open", e));
        }
        if (GetFileType(handle_.get()) != FILE_TYPE_DISK) {
            handle_.Close();
            Throw(Status::Unsupported, L"not a regular file");
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(handle_.get(), &size) || size.QuadPart < 0) {
            const DWORD e = GetLastError();
            handle_.Close();
            Throw(Status::Unreadable, Win32Text(L"size", e));
        }
        size_ = size.QuadPart;
    }

    const std::wstring& Path() const { return path_; }
    bool Failed() const { return failed_; }
    std::int64_t Size() const { return size_; }
    void Close() { handle_.Close(); }
    bool Flush() { return handle_.valid() && FlushFileBuffers(handle_.get()) != 0; }
    HANDLE Native() const { return handle_.get(); }

    // Cached; returns the bytes actually read (0 at or after the end).
    size_t ReadAt(std::int64_t offset, void* out, size_t length) {
        auto* dst = static_cast<char*>(out);
        size_t total = 0;
        while (total < length && handle_.valid() && offset >= 0) {
            const std::int64_t at = offset + static_cast<std::int64_t>(total);
            if (at >= size_) {
                break;
            }
            if (at >= cacheStart_ && at < cacheStart_ + static_cast<std::int64_t>(cache_.size())) {
                const size_t skip = static_cast<size_t>(at - cacheStart_);
                const size_t n = std::min(length - total, cache_.size() - skip);
                std::memcpy(dst + total, cache_.data() + skip, n);
                total += n;
                continue;
            }
            if (length - total >= kReadAhead) {
                const size_t n = RawRead(at, dst + total, length - total);
                if (n == 0) {
                    break;
                }
                total += n;
                continue;
            }
            cache_.resize(kReadAhead);
            const size_t n = RawRead(at, cache_.data(), kReadAhead);
            cache_.resize(n);
            cacheStart_ = at;
            if (n == 0) {
                break;
            }
        }
        return total;
    }

    // For scattered small reads: no read-ahead.
    size_t ReadScattered(std::int64_t offset, void* out, size_t length) {
        return offset >= 0 && offset < size_ && handle_.valid() ? RawRead(offset, out, std::min<size_t>(length, static_cast<size_t>(size_ - offset))) : 0;
    }

    bool WriteAt(std::int64_t offset, const void* data, size_t length) {
        cache_.clear();
        if (!writable_ || !handle_.valid() || offset < 0) {
            failed_ = true;
            return false;
        }
        const auto* src = static_cast<const char*>(data);
        size_t total = 0;
        while (total < length) {
            LARGE_INTEGER at{};
            at.QuadPart = offset + static_cast<std::int64_t>(total);
            const DWORD want = static_cast<DWORD>(std::min<size_t>(length - total, 1u << 30));
            DWORD put = 0;
            if (!SetFilePointerEx(handle_.get(), at, nullptr, FILE_BEGIN) ||
                !WriteFile(handle_.get(), src + total, want, &put, nullptr) || put == 0) {
                failed_ = true;
                return false;
            }
            total += put;
        }
        size_ = std::max(size_, offset + static_cast<std::int64_t>(length));
        return true;
    }

    TagLib::FileName name() const override { return TagLib::FileName(path_.c_str()); }

    TagLib::ByteVector readBlock(size_t length) override {
        if (length == 0 || pos_ >= size_ || !handle_.valid()) {
            return {};
        }
        length = std::min({length, kMaxBlock, static_cast<size_t>(size_ - pos_)});
        TagLib::ByteVector block(static_cast<unsigned int>(length), 0);
        const size_t got = ReadAt(pos_, block.data(), length);
        block.resize(static_cast<unsigned int>(got));
        pos_ += static_cast<std::int64_t>(got);
        return block;
    }

    void writeBlock(const TagLib::ByteVector& data) override {
        if (WriteAt(pos_, data.data(), data.size())) {
            pos_ += data.size();
        }
    }

    void insert(const TagLib::ByteVector& data, TagLib::offset_t start = 0, size_t replace = 0) override {
        if (start < 0 || start > size_) {
            failed_ = true;
            return;
        }
        replace = std::min(replace, static_cast<size_t>(size_ - start));
        const std::int64_t grow = static_cast<std::int64_t>(data.size()) - static_cast<std::int64_t>(replace);
        if (grow > 0) {
            const std::int64_t oldSize = size_;
            const std::int64_t tail = start + static_cast<std::int64_t>(replace);
            std::vector<char> chunk(static_cast<size_t>(std::min<std::int64_t>(kCopyChunk, std::max<std::int64_t>(oldSize - tail, 1))));
            std::int64_t remaining = oldSize - tail;
            while (remaining > 0 && !failed_) {
                const size_t n = static_cast<size_t>(std::min<std::int64_t>(chunk.size(), remaining));
                const std::int64_t from = tail + remaining - static_cast<std::int64_t>(n);
                if (ReadAt(from, chunk.data(), n) != n || !WriteAt(from + grow, chunk.data(), n)) {
                    failed_ = true;
                    return;
                }
                remaining -= static_cast<std::int64_t>(n);
            }
        }
        if (!data.isEmpty() && !WriteAt(start, data.data(), data.size())) {
            return;
        }
        if (grow < 0) {
            removeBlock(start + data.size(), static_cast<size_t>(-grow));
        }
    }

    void removeBlock(TagLib::offset_t start = 0, size_t length = 0) override {
        if (start < 0 || start > size_ || length == 0) {
            return;
        }
        length = std::min(length, static_cast<size_t>(size_ - start));
        const std::int64_t end = size_;
        std::int64_t from = start + static_cast<std::int64_t>(length);
        std::int64_t to = start;
        std::vector<char> chunk(kCopyChunk);
        while (from < end && !failed_) {
            const size_t n = static_cast<size_t>(std::min<std::int64_t>(chunk.size(), end - from));
            if (ReadAt(from, chunk.data(), n) != n || !WriteAt(to, chunk.data(), n)) {
                failed_ = true;
                return;
            }
            from += static_cast<std::int64_t>(n);
            to += static_cast<std::int64_t>(n);
        }
        truncate(to);
    }

    bool readOnly() const override { return !writable_; }
    bool isOpen() const override { return handle_.valid(); }

    void seek(TagLib::offset_t offset, Position position = Beginning) override {
        std::int64_t target = offset;
        if (position == Current) {
            target = pos_ + offset;
        } else if (position == End) {
            target = size_ + offset;
        }
        if (target >= 0) {
            pos_ = target;
        }
    }

    void clear() override {}
    TagLib::offset_t tell() const override { return pos_; }
    TagLib::offset_t length() override { return size_; }

    void truncate(TagLib::offset_t length) override {
        cache_.clear();
        LARGE_INTEGER at{};
        at.QuadPart = length;
        if (!writable_ || length < 0 || !SetFilePointerEx(handle_.get(), at, nullptr, FILE_BEGIN) || !SetEndOfFile(handle_.get())) {
            failed_ = true;
            return;
        }
        size_ = length;
    }

private:
    size_t RawRead(std::int64_t offset, void* out, size_t length) {
        auto* dst = static_cast<char*>(out);
        size_t total = 0;
        while (total < length) {
            LARGE_INTEGER at{};
            at.QuadPart = offset + static_cast<std::int64_t>(total);
            const DWORD want = static_cast<DWORD>(std::min<size_t>(length - total, 1u << 30));
            DWORD got = 0;
            if (!SetFilePointerEx(handle_.get(), at, nullptr, FILE_BEGIN) || !ReadFile(handle_.get(), dst + total, want, &got, nullptr) ||
                got == 0) {
                break;
            }
            total += got;
        }
        return total;
    }

    std::wstring path_;
    bool writable_;
    Handle handle_;
    std::int64_t size_ = 0;
    std::int64_t pos_ = 0;
    std::int64_t cacheStart_ = 0;
    std::vector<char> cache_;
    bool failed_ = false;
};

// TagLib runs on untrusted bytes: a hardware fault inside it (bad pointer, division by zero) must not take the
// application down. Only such faults are caught here; C++ exceptions pass through.
int FaultFilter(unsigned long code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_PRIV_INSTRUCTION:
        return EXCEPTION_EXECUTE_HANDLER;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }
}

bool RunGuarded(void (*function)(void*), void* context) {
    __try {
        function(context);
        return true;
    } __except (FaultFilter(GetExceptionCode())) {
        return false;
    }
}

template <class F>
bool TryGuarded(F&& body) {
    return RunGuarded([](void* context) { (*static_cast<std::remove_reference_t<F>*>(context))(); }, &body);
}

enum class Kind {
    None, Mpeg, Flac, OggVorbis, OggOpus, OggSpeex, OggFlac, Mp4, Asf, Wav, Aiff, Ape, WavPack, Mpc, TrueAudio, Dsf,
    Dsdiff, Matroska,
};

struct Doc {
    Kind kind = Kind::None;
    std::unique_ptr<FileStream> stream;
    std::unique_ptr<TagLib::File> file;

    // After a fault inside TagLib its objects are in an unknown state: leaking them is safer than destroying them.
    void Abandon() {
        static_cast<void>(file.release());
        if (stream) {
            stream->Close();
        }
    }
};

template <class T>
T& As(Doc& doc) {
    return static_cast<T&>(*doc.file);
}

bool MpegExtension(const std::wstring& ext) {
    return ext == L"mp3" || ext == L"mp2" || ext == L"mp1" || ext == L"mpa" || ext == L"aac";
}

Kind ClassifyOgg(FileStream& stream) {
    std::array<std::uint8_t, 27 + 255 + 16> head{};
    const size_t n = stream.ReadAt(0, head.data(), head.size());
    if (n < 28 || head[4] != 0) {
        Throw(Status::Unreadable, L"damaged Ogg page");
    }
    const size_t at = 27 + head[26];
    if (at + 8 > n) {
        Throw(Status::Unreadable, L"damaged Ogg page");
    }
    const std::uint8_t* p = head.data() + at;
    if (std::memcmp(p, "\x01vorbis", 7) == 0) {
        return Kind::OggVorbis;
    }
    if (std::memcmp(p, "OpusHead", 8) == 0) {
        return Kind::OggOpus;
    }
    if (std::memcmp(p, "Speex   ", 8) == 0) {
        return Kind::OggSpeex;
    }
    if (std::memcmp(p, "\x7f" "FLAC", 5) == 0) {
        return Kind::OggFlac;
    }
    Throw(Status::Unsupported, L"Ogg stream with a codec TagLib does not know");
}

bool IsId3Header(const std::uint8_t* h) {
    return std::memcmp(h, "ID3", 3) == 0 && h[3] < 0xFF && h[4] < 0xFF && ((h[6] | h[7] | h[8] | h[9]) & 0x80) == 0;
}

std::int64_t Id3Size(const std::uint8_t* h) {
    return 10 + ((h[6] << 21) | (h[7] << 14) | (h[8] << 7) | h[9]) + ((h[5] & 0x10) ? 10 : 0);
}

// The content decides, the extension only breaks ties (MP3 and AAC streams have no magic number).
Kind Classify(FileStream& stream, const std::wstring& ext) {
    const std::int64_t size = stream.Size();
    if (size <= 0) {
        Throw(Status::Unreadable, L"empty file");
    }
    std::array<std::uint8_t, 64> head{};
    const auto load = [&](std::int64_t at) {
        head.fill(0);
        stream.ReadAt(at, head.data(), head.size());
    };
    std::int64_t at = 0;
    bool id3 = false;
    for (int i = 0; i < 3; ++i) {
        load(at);
        if (!IsId3Header(head.data())) {
            break;
        }
        at += Id3Size(head.data());
        id3 = true;
        if (at >= size) {
            return Kind::Mpeg;
        }
    }
    load(at);
    const std::uint8_t* p = head.data();
    if (Tag4(p, "fLaC")) {
        return Kind::Flac;
    }
    if (Tag4(p, "wvpk")) {
        return Kind::WavPack;
    }
    if (Tag4(p, "MAC ")) {
        return Kind::Ape;
    }
    if (Tag4(p, "MPCK") || std::memcmp(p, "MP+", 3) == 0) {
        return Kind::Mpc;
    }
    if (Tag4(p, "TTA1")) {
        return Kind::TrueAudio;
    }
    if (at == 0) {
        static const std::uint8_t asf[16] = {0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11,
                                             0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C};
        if (Tag4(p, "OggS")) {
            return ClassifyOgg(stream);
        }
        if (Tag4(p, "RIFF") && Tag4(p + 8, "WAVE")) {
            return Kind::Wav;
        }
        if (Tag4(p, "FORM") && (Tag4(p + 8, "AIFF") || Tag4(p + 8, "AIFC"))) {
            return Kind::Aiff;
        }
        if (Tag4(p, "FRM8") && Tag4(p + 12, "DSD ")) {
            return Kind::Dsdiff;
        }
        if (Tag4(p, "DSD ")) {
            return Kind::Dsf;
        }
        if (Tag4(p + 4, "ftyp")) {
            if (Tag4(p + 8, "qt  ")) {
                Throw(Status::Unsupported, L"QuickTime movie");
            }
            return Kind::Mp4;
        }
        if (Tag4(p + 4, "moov") || Tag4(p + 4, "mdat") || Tag4(p + 4, "free") || Tag4(p + 4, "wide") || Tag4(p + 4, "skip")) {
            return Kind::Mp4;
        }
        if (std::memcmp(p, asf, 16) == 0) {
            return Kind::Asf;
        }
        if (p[0] == 0x1A && p[1] == 0x45 && p[2] == 0xDF && p[3] == 0xA3) {
            return Kind::Matroska;
        }
    }
    if (id3 || MpegExtension(ext)) {
        return Kind::Mpeg;
    }
    if (p[0] == 0xFF && (p[1] & 0xE0) == 0xE0 && KnownExtension(ext)) {
        return Kind::Mpeg;
    }
    if (KnownExtension(ext)) {
        Throw(Status::Unreadable, L"the content does not match the extension");
    }
    Throw(Status::Unsupported, L"not an audio or video format with tags");
}

std::unique_ptr<TagLib::File> NewFile(Kind kind, TagLib::IOStream* stream, bool properties) {
    const TagLib::AudioProperties::ReadStyle style = TagLib::AudioProperties::Average;
    switch (kind) {
    case Kind::Mpeg: return std::make_unique<TagLib::MPEG::File>(stream, properties, style);
    case Kind::Flac: return std::make_unique<TagLib::FLAC::File>(stream, properties, style);
    case Kind::OggVorbis: return std::make_unique<TagLib::Ogg::Vorbis::File>(stream, properties, style);
    case Kind::OggOpus: return std::make_unique<TagLib::Ogg::Opus::File>(stream, properties, style);
    case Kind::OggSpeex: return std::make_unique<TagLib::Ogg::Speex::File>(stream, properties, style);
    case Kind::OggFlac: return std::make_unique<TagLib::Ogg::FLAC::File>(stream, properties, style);
    case Kind::Mp4: return std::make_unique<TagLib::MP4::File>(stream, properties, style);
    case Kind::Asf: return std::make_unique<TagLib::ASF::File>(stream, properties, style);
    case Kind::Wav: return std::make_unique<TagLib::RIFF::WAV::File>(stream, properties, style);
    case Kind::Aiff: return std::make_unique<TagLib::RIFF::AIFF::File>(stream, properties, style);
    case Kind::Ape: return std::make_unique<TagLib::APE::File>(stream, properties, style);
    case Kind::WavPack: return std::make_unique<TagLib::WavPack::File>(stream, properties, style);
    case Kind::Mpc: return std::make_unique<TagLib::MPC::File>(stream, properties, style);
    case Kind::TrueAudio: return std::make_unique<TagLib::TrueAudio::File>(stream, properties, style);
    case Kind::Dsf: return std::make_unique<TagLib::DSF::File>(stream, properties, style);
    case Kind::Dsdiff: return std::make_unique<TagLib::DSDIFF::File>(stream, properties, style);
    case Kind::Matroska: return std::make_unique<TagLib::Matroska::File>(stream, properties, style);
    default: return nullptr;
    }
}

void OpenFile(Doc& doc, bool properties) {
    doc.file = NewFile(doc.kind, doc.stream.get(), properties);
    if (!doc.file || !doc.file->isValid()) {
        Throw(Status::Unreadable, L"TagLib cannot parse the file");
    }
    if (doc.kind == Kind::Mpeg) {
        auto& file = As<TagLib::MPEG::File>(doc);
        if (!file.hasID3v2Tag() && !file.hasID3v1Tag() && !file.hasAPETag() && file.firstFrameOffset() < 0) {
            Throw(Status::Unreadable, L"no MPEG audio frame and no tag");
        }
    }
}

template <class P>
AudioProperties ConvertAudio(const P* p) {
    AudioProperties audio;
    if (p == nullptr) {
        return audio;
    }
    audio.lengthMs = std::max(0, p->lengthInMilliseconds());
    audio.bitrate = std::max(0, p->bitrate());
    audio.sampleRate = std::max(0, p->sampleRate());
    audio.channels = std::max(0, p->channels());
    if constexpr (requires { p->bitsPerSample(); }) {
        audio.bitsPerSample = std::max(0, p->bitsPerSample());
    }
    return audio;
}

AudioProperties AudioOf(Doc& doc) {
    switch (doc.kind) {
    case Kind::Mpeg: return ConvertAudio(As<TagLib::MPEG::File>(doc).audioProperties());
    case Kind::Flac: return ConvertAudio(As<TagLib::FLAC::File>(doc).audioProperties());
    case Kind::OggVorbis: return ConvertAudio(As<TagLib::Ogg::Vorbis::File>(doc).audioProperties());
    case Kind::OggOpus: return ConvertAudio(As<TagLib::Ogg::Opus::File>(doc).audioProperties());
    case Kind::OggSpeex: return ConvertAudio(As<TagLib::Ogg::Speex::File>(doc).audioProperties());
    case Kind::OggFlac: return ConvertAudio(As<TagLib::Ogg::FLAC::File>(doc).audioProperties());
    case Kind::Mp4: return ConvertAudio(As<TagLib::MP4::File>(doc).audioProperties());
    case Kind::Asf: return ConvertAudio(As<TagLib::ASF::File>(doc).audioProperties());
    case Kind::Wav: return ConvertAudio(As<TagLib::RIFF::WAV::File>(doc).audioProperties());
    case Kind::Aiff: return ConvertAudio(As<TagLib::RIFF::AIFF::File>(doc).audioProperties());
    case Kind::Ape: return ConvertAudio(As<TagLib::APE::File>(doc).audioProperties());
    case Kind::WavPack: return ConvertAudio(As<TagLib::WavPack::File>(doc).audioProperties());
    case Kind::Mpc: return ConvertAudio(As<TagLib::MPC::File>(doc).audioProperties());
    case Kind::TrueAudio: return ConvertAudio(As<TagLib::TrueAudio::File>(doc).audioProperties());
    case Kind::Dsf: return ConvertAudio(As<TagLib::DSF::File>(doc).audioProperties());
    case Kind::Dsdiff: return ConvertAudio(As<TagLib::DSDIFF::File>(doc).audioProperties());
    case Kind::Matroska: return ConvertAudio(As<TagLib::Matroska::File>(doc).audioProperties());
    default: return {};
    }
}

std::wstring FormatName(Doc& doc, const std::wstring& ext) {
    switch (doc.kind) {
    case Kind::Mpeg: {
        const auto* p = As<TagLib::MPEG::File>(doc).audioProperties();
        if (p != nullptr) {
            return p->isADTS() ? L"AAC" : p->layer() == 1 ? L"MP1" : p->layer() == 2 ? L"MP2" : L"MP3";
        }
        return ext == L"aac" ? L"AAC" : ext == L"mp2" ? L"MP2" : ext == L"mp1" ? L"MP1" : L"MP3";
    }
    case Kind::Flac: return L"FLAC";
    case Kind::OggVorbis: return L"Ogg Vorbis";
    case Kind::OggOpus: return L"Opus";
    case Kind::OggSpeex: return L"Speex";
    case Kind::OggFlac: return L"Ogg FLAC";
    case Kind::Mp4: return L"MP4";
    case Kind::Asf: return L"WMA";
    case Kind::Wav: return L"WAV";
    case Kind::Aiff: {
        const auto* p = As<TagLib::RIFF::AIFF::File>(doc).audioProperties();
        return p != nullptr && p->isAiffC() ? L"AIFF-C" : L"AIFF";
    }
    case Kind::Ape: return L"APE";
    case Kind::WavPack: return L"WavPack";
    case Kind::Mpc: return L"Musepack";
    case Kind::TrueAudio: return L"TrueAudio";
    case Kind::Dsf: return L"DSF";
    case Kind::Dsdiff: return L"DSDIFF";
    case Kind::Matroska: {
        const auto* p = As<TagLib::Matroska::File>(doc).audioProperties();
        const bool webm = (p != nullptr && p->docType() == "webm") || ext == L"webm";
        return webm ? L"WebM" : L"Matroska";
    }
    default: return {};
    }
}

struct Model {
    std::vector<Field> fields;
    std::vector<Picture> pictures;
    int fieldSource = -1;   // index in Sources::tags of the tag the fields come from
    int pictureSource = -1; // same for the pictures, or kFileLevel
};

constexpr int kFileLevel = -2;

struct Sources {
    std::vector<TagLib::Tag*> tags; // in priority order; the first one with visible fields is the one shown
    TagLib::File* pictureFile = nullptr; // pictures kept by the file itself (FLAC blocks, Matroska attachments)
};

Sources SourcesOf(Doc& doc) {
    Sources s;
    switch (doc.kind) {
    case Kind::Mpeg: {
        auto& f = As<TagLib::MPEG::File>(doc);
        s.tags = {f.ID3v2Tag(false), f.APETag(false), f.ID3v1Tag(false)};
        break;
    }
    case Kind::Flac: {
        auto& f = As<TagLib::FLAC::File>(doc);
        s.tags = {f.xiphComment(false), f.ID3v2Tag(false), f.ID3v1Tag(false)};
        s.pictureFile = &f;
        break;
    }
    case Kind::Wav: {
        auto& f = As<TagLib::RIFF::WAV::File>(doc);
        s.tags = {f.ID3v2Tag(), f.InfoTag()};
        break;
    }
    case Kind::Dsdiff: s.tags = {As<TagLib::DSDIFF::File>(doc).ID3v2Tag(false)}; break;
    case Kind::Ape: {
        auto& f = As<TagLib::APE::File>(doc);
        s.tags = {f.APETag(false), f.ID3v1Tag(false)};
        break;
    }
    case Kind::WavPack: {
        auto& f = As<TagLib::WavPack::File>(doc);
        s.tags = {f.APETag(false), f.ID3v1Tag(false)};
        break;
    }
    case Kind::Mpc: {
        auto& f = As<TagLib::MPC::File>(doc);
        s.tags = {f.APETag(false), f.ID3v1Tag(false)};
        break;
    }
    case Kind::TrueAudio: {
        auto& f = As<TagLib::TrueAudio::File>(doc);
        s.tags = {f.ID3v2Tag(false), f.ID3v1Tag(false)};
        break;
    }
    case Kind::Matroska: {
        auto& f = As<TagLib::Matroska::File>(doc);
        s.tags = {f.tag(false)};
        s.pictureFile = &f;
        break;
    }
    default: s.tags = {doc.file->tag()}; break;
    }
    return s;
}

bool IsHiddenKey(const TagLib::String& key) {
    const std::wstring raw = key.toWString();
    return raw.empty() || NormalizeFieldName(raw) != raw;
}

int StandardRank(const std::wstring& name) {
    const auto& fields = StandardFields();
    const auto it = std::find(fields.begin(), fields.end(), name);
    return it == fields.end() ? static_cast<int>(fields.size()) : static_cast<int>(it - fields.begin());
}

void SortFields(std::vector<Field>& fields) {
    std::sort(fields.begin(), fields.end(), [](const Field& a, const Field& b) {
        const int ra = StandardRank(a.name);
        const int rb = StandardRank(b.name);
        return ra != rb ? ra < rb : a.name < b.name;
    });
}

void AddValues(std::vector<Field>& fields, const std::wstring& name, const std::vector<std::wstring>& values) {
    if (values.empty()) {
        return;
    }
    for (Field& f : fields) {
        if (f.name == name) {
            f.values.insert(f.values.end(), values.begin(), values.end());
            return;
        }
    }
    fields.push_back(Field{name, values});
}

std::vector<Field> VisibleFields(const TagLib::PropertyMap& map) {
    std::vector<Field> fields;
    for (auto it = map.begin(); it != map.end(); ++it) {
        if (IsHiddenKey(it->first)) {
            continue;
        }
        std::vector<std::wstring> values;
        for (const TagLib::String& v : it->second) {
            std::wstring text = FromTag(v);
            if (!text.empty()) {
                values.push_back(std::move(text));
            }
        }
        AddValues(fields, FromTag(it->first), values);
    }
    SortFields(fields);
    return fields;
}

// Properties the editor does not show (invalid names) travel through setProperties unchanged, so that they survive.
TagLib::PropertyMap HiddenOf(const TagLib::PropertyMap& map) {
    TagLib::PropertyMap hidden;
    for (auto it = map.begin(); it != map.end(); ++it) {
        if (IsHiddenKey(it->first)) {
            hidden.insert(it->first, it->second);
        }
    }
    return hidden;
}

TagLib::StringList ToStringList(const std::vector<std::wstring>& values) {
    TagLib::StringList list;
    for (const std::wstring& v : values) {
        list.append(TagLib::String(v));
    }
    return list;
}

TagLib::PropertyMap ToProperties(const std::vector<Field>& fields, const TagLib::PropertyMap& hidden) {
    TagLib::PropertyMap map = hidden;
    for (const Field& f : fields) {
        map.replace(TagLib::String(f.name), ToStringList(f.values));
    }
    return map;
}

// ASF keeps its own attributes beside the properties TagLib maps: those that are Unicode strings and that no
// property covers are the custom fields.
bool AsfMapsToProperty(const TagLib::String& attributeName) {
    TagLib::ASF::Tag scratch;
    scratch.addAttribute(attributeName, TagLib::ASF::Attribute(TagLib::String("x")));
    return !scratch.properties().isEmpty();
}

bool AsfIsPropertyKey(const std::wstring& name) {
    TagLib::ASF::Tag scratch;
    TagLib::PropertyMap map;
    map.insert(TagLib::String(name), TagLib::StringList(TagLib::String("x")));
    return scratch.setProperties(map).isEmpty();
}

void AddAsfCustomFields(const TagLib::ASF::Tag& tag, std::vector<Field>& fields) {
    const auto& attributes = tag.attributeListMap();
    for (auto it = attributes.begin(); it != attributes.end(); ++it) {
        const std::wstring name = NormalizeFieldName(it->first.toWString());
        if (name.empty() || AsfMapsToProperty(it->first) || AsfIsPropertyKey(name)) {
            continue;
        }
        std::vector<std::wstring> values;
        bool text = true;
        for (const TagLib::ASF::Attribute& a : it->second) {
            if (a.type() != TagLib::ASF::Attribute::UnicodeType) {
                text = false;
                break;
            }
            std::wstring value = FromTag(a.toString());
            if (!value.empty()) {
                values.push_back(std::move(value));
            }
        }
        if (text) {
            AddValues(fields, name, values);
        }
    }
    SortFields(fields);
}

std::vector<Field> FieldsOf(Kind kind, TagLib::Tag& tag) {
    std::vector<Field> fields = VisibleFields(tag.properties());
    if (kind == Kind::Asf) {
        AddAsfCustomFields(static_cast<TagLib::ASF::Tag&>(tag), fields);
    }
    return fields;
}

// Matroska has no picture type: it travels in the name of the attached file ("front-cover.jpg").
std::wstring PictureTypeFromFileName(std::wstring name) {
    const size_t dot = name.rfind(L'.');
    if (dot != std::wstring::npos) {
        name.erase(dot);
    }
    const size_t dash = name.rfind(L'-');
    if (dash != std::wstring::npos && dash + 1 < name.size() &&
        std::all_of(name.begin() + static_cast<std::ptrdiff_t>(dash) + 1, name.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; })) {
        name.erase(dash);
    }
    for (wchar_t& c : name) {
        if (c == L'-' || c == L'_') {
            c = L' ';
        }
    }
    for (const wchar_t* type : kPictureTypes) {
        if (EqualsNoCase(name, type)) {
            return type;
        }
    }
    return EqualsNoCase(name.substr(0, 5), L"cover") || EqualsNoCase(name, L"folder") ? L"Front Cover" : L"Other";
}

std::wstring PictureFileName(const std::wstring& type, ImageKind kind, std::set<std::wstring>& used) {
    std::wstring base;
    for (const wchar_t c : type) {
        base += c == L' ' ? L'-' : AsciiLower(c);
    }
    const wchar_t* ext = kind == ImageKind::Png ? L".png" : kind == ImageKind::Gif ? L".gif" : kind == ImageKind::Bmp ? L".bmp"
                         : kind == ImageKind::Webp ? L".webp" : L".jpg";
    std::wstring name = base + ext;
    for (int n = 2; !used.insert(name).second; ++n) {
        name = base + L"-" + std::to_wstring(n) + ext;
    }
    return name;
}

std::vector<Picture> PicturesOf(const TagLib::List<TagLib::VariantMap>& list, bool onlyOne) {
    size_t only = 0;
    if (onlyOne) {
        size_t i = 0;
        for (const TagLib::VariantMap& m : list) {
            if (!m.value("data").toByteVector().isEmpty() &&
                CanonicalPictureType(FromTag(m.value("pictureType").toString())) == L"Front Cover") {
                only = i;
                break;
            }
            ++i;
        }
    }
    std::vector<Picture> out;
    size_t index = 0;
    for (const TagLib::VariantMap& m : list) {
        const size_t current = index++;
        if (onlyOne && current != only) {
            continue;
        }
        const TagLib::ByteVector data = m.value("data").toByteVector();
        if (data.isEmpty()) {
            continue;
        }
        Picture p;
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(data.data());
        p.data.assign(bytes, bytes + data.size());
        const std::wstring fileName = FromTag(m.value("fileName").toString());
        p.type = fileName.empty() ? CanonicalPictureType(FromTag(m.value("pictureType").toString()))
                                  : PictureTypeFromFileName(fileName);
        p.description = FromTag(m.value("description").toString());
        p.mime = ImageMimeType(p.data);
        if (p.mime.empty()) {
            const std::wstring stored = FromTag(m.value("mimeType").toString());
            if (stored.rfind(L"image/", 0) == 0) {
                p.mime = stored;
            }
        }
        out.push_back(std::move(p));
    }
    std::stable_partition(out.begin(), out.end(), [](const Picture& p) { return p.type == L"Front Cover"; });
    return out;
}

Model ReadModel(Doc& doc, bool withPictures, bool onlyOnePicture = false) {
    Model model;
    const Sources sources = SourcesOf(doc);
    for (size_t i = 0; i < sources.tags.size(); ++i) {
        if (sources.tags[i] == nullptr) {
            continue;
        }
        std::vector<Field> fields = FieldsOf(doc.kind, *sources.tags[i]);
        if (!fields.empty()) {
            model.fields = std::move(fields);
            model.fieldSource = static_cast<int>(i);
            break;
        }
    }
    if (!withPictures) {
        return model;
    }
    if (sources.pictureFile != nullptr) {
        model.pictures = PicturesOf(sources.pictureFile->complexProperties("PICTURE"), onlyOnePicture);
        if (!model.pictures.empty()) {
            model.pictureSource = kFileLevel;
            return model;
        }
    }
    for (size_t i = 0; i < sources.tags.size(); ++i) {
        if (sources.tags[i] == nullptr) {
            continue;
        }
        model.pictures = PicturesOf(sources.tags[i]->complexProperties("PICTURE"), onlyOnePicture);
        if (!model.pictures.empty()) {
            model.pictureSource = static_cast<int>(i);
            break;
        }
    }
    return model;
}

TagLib::List<TagLib::VariantMap> ToVariants(const std::vector<Picture>& pictures, bool dimensions) {
    TagLib::List<TagLib::VariantMap> list;
    for (const Picture& p : pictures) {
        TagLib::VariantMap m;
        m.insert("data", TagLib::ByteVector(reinterpret_cast<const char*>(p.data.data()), static_cast<unsigned int>(p.data.size())));
        m.insert("mimeType", TagLib::String(p.mime));
        m.insert("description", TagLib::String(p.description));
        m.insert("pictureType", TagLib::String(p.type));
        if (dimensions) {
            const ImageInfo info = SniffImage(p.data);
            m.insert("width", info.width);
            m.insert("height", info.height);
            m.insert("numColors", info.colors);
            m.insert("colorDepth", info.depth);
        }
        list.append(m);
    }
    return list;
}

struct Request {
    std::vector<Field> fields;
    std::vector<Picture> pictures;
    std::vector<size_t> number;         // position of each picture in the caller's list, 1-based
    std::vector<std::wstring> rejected; // names no format can hold
};

std::wstring Trim(std::wstring_view s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] <= L' ' || s[b] == 0xA0)) {
        ++b;
    }
    while (e > b && (s[e - 1] <= L' ' || s[e - 1] == 0xA0)) {
        --e;
    }
    return std::wstring(s.substr(b, e - b));
}

Request Normalize(const Info& info) {
    Request req;
    if (info.pictures.size() > kMaxPictures) {
        Throw(Status::TooLarge, L"more than " + std::to_wstring(kMaxPictures) + L" pictures");
    }
    std::vector<std::pair<size_t, Picture>> pictures;
    for (size_t i = 0; i < info.pictures.size(); ++i) {
        const Picture& in = info.pictures[i];
        const std::wstring label = L"picture " + std::to_wstring(i + 1);
        if (in.data.size() > kMaxPictureBytes || in.description.size() > kMaxValueChars) {
            Throw(Status::TooLarge, label + L" exceeds the size limit");
        }
        const ImageInfo image = SniffImage(in.data);
        Picture out;
        out.type = CanonicalPictureType(in.type);
        out.mime = MimeOf(image.kind);
        out.description = CleanText(in.description);
        out.data = in.data;
        pictures.emplace_back(i + 1, std::move(out));
    }
    std::stable_partition(pictures.begin(), pictures.end(), [](const auto& p) { return p.second.type == L"Front Cover"; });
    for (auto& [number, picture] : pictures) {
        req.number.push_back(number);
        req.pictures.push_back(std::move(picture));
    }

    std::map<std::wstring, size_t> index;
    for (const Field& in : info.fields) {
        std::vector<std::wstring> values;
        for (const std::wstring& raw : in.values) {
            if (raw.size() > kMaxValueChars) {
                Throw(Status::TooLarge, L"a value of " + in.name + L" exceeds " + std::to_wstring(kMaxValueChars) + L" characters");
            }
            std::wstring text = CleanText(raw);
            if (!text.empty()) {
                values.push_back(std::move(text));
            }
        }
        if (values.empty()) {
            continue;
        }
        const std::wstring name = NormalizeFieldName(in.name);
        if (name.empty()) {
            if (std::find(req.rejected.begin(), req.rejected.end(), in.name) == req.rejected.end()) {
                req.rejected.push_back(in.name);
            }
            continue;
        }
        const auto [it, added] = index.emplace(name, req.fields.size());
        if (added) {
            req.fields.push_back(Field{name, {}});
        }
        Field& field = req.fields[it->second];
        for (std::wstring& v : values) {
            if (std::find(field.values.begin(), field.values.end(), v) == field.values.end()) {
                field.values.push_back(std::move(v));
            }
        }
        if (field.values.size() > kMaxValues) {
            Throw(Status::TooLarge, L"more than " + std::to_wstring(kMaxValues) + L" values in " + name);
        }
    }
    if (req.fields.size() > kMaxFields) {
        Throw(Status::TooLarge, L"more than " + std::to_wstring(kMaxFields) + L" fields");
    }
    SortFields(req.fields);
    return req;
}

// A picture of a format the engine does not identify (empty mime) is accepted only when the file holds those very bytes
// already: an editor that read an exotic cover can save the title without losing it, and no unknown bytes are added.
void KeepKnownPictures(Request& req, const Model& current) {
    std::vector<bool> taken(current.pictures.size(), false);
    for (size_t i = 0; i < req.pictures.size(); ++i) {
        Picture& p = req.pictures[i];
        if (!p.mime.empty()) {
            continue;
        }
        size_t j = 0;
        while (j < current.pictures.size() && (taken[j] || current.pictures[j].data != p.data)) {
            ++j;
        }
        if (j == current.pictures.size()) {
            Throw(Status::Unsupported, L"picture " + std::to_wstring(req.number[i]) + L" is not a JPEG, PNG, GIF, BMP or WebP image");
        }
        taken[j] = true;
        p.mime = current.pictures[j].mime;
    }
}

// ASF stores the first value of an attribute apart from the others and TagLib reads them back in the order of the
// objects of the file: for this format the set of values (and of pictures) is kept, not their order.
bool SameValues(const std::vector<std::wstring>& a, const std::vector<std::wstring>& b, bool unordered) {
    if (!unordered || a.size() < 2) {
        return a == b;
    }
    std::vector<std::wstring> x = a;
    std::vector<std::wstring> y = b;
    std::sort(x.begin(), x.end());
    std::sort(y.begin(), y.end());
    return x == y;
}

bool SameFields(const std::vector<Field>& a, const std::vector<Field>& b, bool unordered = false) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [unordered](const Field& x, const Field& y) {
               return x.name == y.name && SameValues(x.values, y.values, unordered);
           });
}

bool SamePicture(const Picture& x, const Picture& y) { return x.type == y.type && x.description == y.description && x.data == y.data; }

bool SamePictures(const std::vector<Picture>& a, const std::vector<Picture>& b, bool unordered = false) {
    if (a.size() != b.size()) {
        return false;
    }
    if (!unordered) {
        return std::equal(a.begin(), a.end(), b.begin(), SamePicture);
    }
    std::vector<bool> taken(b.size(), false);
    for (const Picture& x : a) {
        size_t j = 0;
        while (j < b.size() && (taken[j] || !SamePicture(x, b[j]))) {
            ++j;
        }
        if (j == b.size()) {
            return false;
        }
        taken[j] = true;
    }
    return true;
}

bool SameModel(const std::vector<Field>& fields, const std::vector<Picture>& pictures, const Model& model, bool unordered = false) {
    return SameFields(fields, model.fields, unordered) && SamePictures(pictures, model.pictures, unordered);
}

bool SameModel(const Model& a, const Model& b, bool unordered = false) { return SameModel(a.fields, a.pictures, b, unordered); }

// Numbers are compared as numbers ("03/12" is "3/12", an unknown total "3/0" is "3").
std::wstring CanonicalNumber(const std::wstring& value) {
    const auto strip = [](std::wstring s) {
        const size_t nonZero = s.find_first_not_of(L'0');
        return nonZero == std::wstring::npos ? std::wstring(L"0") : s.substr(nonZero);
    };
    const auto digits = [](const std::wstring& s) {
        return !s.empty() && std::all_of(s.begin(), s.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
    };
    const size_t slash = value.find(L'/');
    const std::wstring first = Trim(value.substr(0, slash));
    if (!digits(first)) {
        return value;
    }
    if (slash == std::wstring::npos) {
        return strip(first);
    }
    const std::wstring second = Trim(value.substr(slash + 1));
    if (!digits(second)) {
        return value;
    }
    const std::wstring total = strip(second);
    return total == L"0" ? strip(first) : strip(first) + L"/" + total;
}

std::wstring CanonicalValue(const std::wstring& name, const std::wstring& value) {
    std::wstring text = Trim(value);
    if (name == L"TRACKNUMBER" || name == L"DISCNUMBER") {
        return CanonicalNumber(text);
    }
    if (name == L"DATE" || name == L"ORIGINALDATE") {
        std::replace(text.begin(), text.end(), L' ', L'T');
    }
    return text;
}

bool IsJoinedByAsf(const std::wstring& name) {
    return name == L"TITLE" || name == L"ARTIST" || name == L"COMMENT" || name == L"COPYRIGHT";
}

constexpr size_t kAsfShortString = 32766; // 65535 bytes with the terminator

// ASF keeps one string for these fields: several values are joined when written.
std::vector<std::wstring> AsfJoined(const std::wstring& name, const std::vector<std::wstring>& values) {
    if (values.size() < 2 || !IsJoinedByAsf(name)) {
        return values;
    }
    const wchar_t* separator = name == L"ARTIST" ? L";" : L"; ";
    std::wstring joined;
    for (size_t i = 0; i < values.size(); ++i) {
        joined += (i > 0 ? separator : L"") + values[i];
    }
    return {joined};
}

bool FieldMatches(Kind kind, const Field& want, const Field& got) {
    std::vector<std::wstring> expected = kind == Kind::Asf ? AsfJoined(want.name, want.values) : want.values;
    std::vector<std::wstring> actual = got.values;
    if (expected.size() != actual.size()) {
        return false;
    }
    for (std::wstring& v : expected) {
        v = CanonicalValue(want.name, v);
    }
    for (std::wstring& v : actual) {
        v = CanonicalValue(want.name, v);
    }
    return SameValues(expected, actual, kind == Kind::Asf);
}

// What the request asked for and the file does not hold (or still holds although it was removed).
std::vector<std::wstring> RejectedBy(Kind kind, const Request& req, const Model& after) {
    std::vector<std::wstring> out = req.rejected;
    const auto add = [&out](const std::wstring& name) {
        if (std::find(out.begin(), out.end(), name) == out.end()) {
            out.push_back(name);
        }
    };
    for (const Field& want : req.fields) {
        const auto it = std::find_if(after.fields.begin(), after.fields.end(), [&](const Field& f) { return f.name == want.name; });
        if (it == after.fields.end() || !FieldMatches(kind, want, *it)) {
            add(want.name);
        }
    }
    for (const Field& got : after.fields) {
        if (std::none_of(req.fields.begin(), req.fields.end(), [&](const Field& f) { return f.name == got.name; })) {
            add(got.name);
        }
    }
    std::vector<bool> taken(after.pictures.size(), false);
    for (size_t i = 0; i < req.pictures.size(); ++i) {
        bool found = false;
        for (size_t j = 0; j < after.pictures.size() && !found; ++j) {
            if (!taken[j] && after.pictures[j].data == req.pictures[i].data) {
                taken[j] = found = true;
            }
        }
        if (!found) {
            add(L"PICTURE " + std::to_wstring(req.number[i]));
        }
    }
    if (std::find(taken.begin(), taken.end(), false) != taken.end()) {
        add(L"PICTURE");
    }
    return out;
}

struct Touched {
    bool id3v2 = false;
    bool id3v1 = false;
    bool ape = false;
    bool info = false;
    TagLib::ID3v2::Version version = TagLib::ID3v2::v4;
};

void ClearVisible(TagLib::Tag& tag) { tag.setProperties(HiddenOf(tag.properties())); }

void SetFields(TagLib::Tag& tag, const std::vector<Field>& fields) {
    tag.setProperties(ToProperties(fields, HiddenOf(tag.properties())));
}

bool HasPictures(const TagLib::Tag& tag) { return !tag.complexProperties("PICTURE").isEmpty(); }

void SetPictures(TagLib::Tag& tag, const std::vector<Picture>& pictures) {
    tag.setComplexProperties("PICTURE", ToVariants(pictures, true));
}

bool HasMultipleValues(const Request& req) {
    return std::any_of(req.fields.begin(), req.fields.end(), [](const Field& f) { return f.values.size() > 1; });
}

// An existing ID3v2.3 tag stays 2.3 (older players), unless the content needs 2.4: several values per frame, or
// dates that 2.3 cannot hold (the caller retries with forceV4 when the check of the written file fails).
TagLib::ID3v2::Version Id3Version(bool exists, const TagLib::ID3v2::Tag* tag, const Request& req, bool forceV4) {
    if (forceV4 || !exists || tag == nullptr || tag->header()->majorVersion() >= 4 || HasMultipleValues(req)) {
        return TagLib::ID3v2::v4;
    }
    return TagLib::ID3v2::v3;
}

TagLib::ID3v2::Version Id3Version(const TagLib::ID3v2::Tag* tag, const Request& req, bool forceV4) {
    return Id3Version(true, tag, req, forceV4);
}

std::wstring Latin1Safe(const std::wstring& text) {
    std::wstring out = text;
    for (wchar_t& c : out) {
        if (c > 0xFF) {
            c = L'?';
        }
    }
    return out;
}

// ID3v1 repeats the few fields it can hold, first value only.
void MirrorId3v1(TagLib::Tag& tag, const std::vector<Field>& fields) {
    static const std::set<std::wstring> kept = {L"TITLE", L"ARTIST", L"ALBUM", L"COMMENT", L"GENRE", L"DATE", L"TRACKNUMBER"};
    TagLib::PropertyMap map;
    for (const Field& f : fields) {
        if (kept.count(f.name) != 0) {
            map.insert(TagLib::String(f.name), TagLib::StringList(TagLib::String(Latin1Safe(f.values.front()))));
        }
    }
    tag.setProperties(map);
}

// Tags that would shadow or duplicate the new content are emptied of what the editor shows (the rest stays).
void ClearShadowed(const Sources& sources, const Model& cur, const Request& req, const TagLib::Tag* fieldTarget,
                   const TagLib::Tag* pictureTarget) {
    for (size_t i = 0; i < sources.tags.size(); ++i) {
        TagLib::Tag* tag = sources.tags[i];
        if (tag == nullptr) {
            continue;
        }
        const int index = static_cast<int>(i);
        if (tag != fieldTarget && (req.fields.empty() || index == cur.fieldSource)) {
            ClearVisible(*tag);
        }
        if (tag != pictureTarget && (req.pictures.empty() ? HasPictures(*tag) : index == cur.pictureSource)) {
            SetPictures(*tag, {});
        }
    }
}

Touched ApplyMpeg(Doc& doc, const Request& req, const Model& cur, bool forceV4) {
    auto& f = As<TagLib::MPEG::File>(doc);
    Touched touched;
    TagLib::ID3v2::Tag* id3v2 = f.ID3v2Tag(true);
    TagLib::APE::Tag* ape = f.hasAPETag() ? f.APETag(false) : nullptr;
    TagLib::ID3v1::Tag* id3v1 = f.hasID3v1Tag() ? f.ID3v1Tag(false) : nullptr;
    touched.version = Id3Version(f.hasID3v2Tag(), id3v2, req, forceV4);

    TagLib::Tag* target = ape != nullptr && cur.fieldSource == 1 ? static_cast<TagLib::Tag*>(ape) : id3v2;
    const auto mark = [&](const TagLib::Tag* tag) {
        touched.id3v2 = touched.id3v2 || tag == id3v2;
        touched.ape = touched.ape || (ape != nullptr && tag == ape);
    };
    if (req.fields.empty()) {
        for (TagLib::Tag* tag : {static_cast<TagLib::Tag*>(f.hasID3v2Tag() ? id3v2 : nullptr), static_cast<TagLib::Tag*>(ape)}) {
            if (tag != nullptr) {
                ClearVisible(*tag);
                mark(tag);
            }
        }
        if (id3v1 != nullptr) {
            ClearVisible(*id3v1);
        }
    } else {
        SetFields(*target, req.fields);
        mark(target);
        if (id3v1 != nullptr) {
            MirrorId3v1(*id3v1, req.fields);
        }
    }
    touched.id3v1 = id3v1 != nullptr;

    if (req.pictures.empty()) {
        for (TagLib::Tag* tag : {static_cast<TagLib::Tag*>(id3v2), static_cast<TagLib::Tag*>(ape)}) {
            if (tag != nullptr && HasPictures(*tag)) {
                SetPictures(*tag, {});
                mark(tag);
            }
        }
    } else {
        SetPictures(*target, req.pictures);
        mark(target);
        const Sources sources = SourcesOf(doc);
        if (cur.pictureSource >= 0 && static_cast<size_t>(cur.pictureSource) < sources.tags.size()) {
            TagLib::Tag* previous = sources.tags[static_cast<size_t>(cur.pictureSource)];
            if (previous != nullptr && previous != target) {
                SetPictures(*previous, {});
                mark(previous);
            }
        }
    }
    return touched;
}

void ApplyFlac(Doc& doc, const Request& req, const Model& cur) {
    auto& f = As<TagLib::FLAC::File>(doc);
    TagLib::Ogg::XiphComment* xiph = f.xiphComment(true);
    SetFields(*xiph, req.fields);
    f.setComplexProperties("PICTURE", ToVariants(req.pictures, true));
    ClearShadowed(SourcesOf(doc), cur, req, xiph, nullptr);
}

void ApplyXiph(Doc& doc, const Request& req) {
    TagLib::Tag* tag = doc.file->tag();
    SetFields(*tag, req.fields);
    SetPictures(*tag, req.pictures);
}

Touched ApplyWav(Doc& doc, const Request& req, bool forceV4) {
    auto& f = As<TagLib::RIFF::WAV::File>(doc);
    Touched touched;
    TagLib::ID3v2::Tag* id3 = f.ID3v2Tag();
    TagLib::RIFF::Info::Tag* info = f.InfoTag();
    touched.version = Id3Version(f.hasID3v2Tag(), id3, req, forceV4);
    if (f.hasInfoTag() || !req.fields.empty()) {
        SetFields(*info, req.fields);
        touched.info = true;
    }
    // INFO holds one value of the common fields only: the ID3v2 chunk takes the rest.
    const bool infoHoldsAll = SameFields(VisibleFields(info->properties()), req.fields);
    if (f.hasID3v2Tag() || !infoHoldsAll || !req.pictures.empty()) {
        SetFields(*id3, req.fields);
        SetPictures(*id3, req.pictures);
        touched.id3v2 = true;
    }
    return touched;
}

void ApplyId3Container(TagLib::ID3v2::Tag& tag, const Request& req) {
    SetFields(tag, req.fields);
    SetPictures(tag, req.pictures);
}

template <class F>
void ApplyApeFamily(F& f, const Request& req) {
    TagLib::APE::Tag* ape = f.APETag(true);
    SetFields(*ape, req.fields);
    SetPictures(*ape, req.pictures);
    if (TagLib::ID3v1::Tag* id3v1 = f.ID3v1Tag(false)) {
        req.fields.empty() ? ClearVisible(*id3v1) : MirrorId3v1(*id3v1, req.fields);
    }
}

void ApplyTrueAudio(Doc& doc, const Request& req) {
    auto& f = As<TagLib::TrueAudio::File>(doc);
    ApplyId3Container(*f.ID3v2Tag(true), req);
    if (TagLib::ID3v1::Tag* id3v1 = f.ID3v1Tag(false)) {
        req.fields.empty() ? ClearVisible(*id3v1) : MirrorId3v1(*id3v1, req.fields);
    }
}

void ApplyAsf(Doc& doc, const Request& req) {
    auto& f = As<TagLib::ASF::File>(doc);
    TagLib::ASF::Tag* tag = f.tag();

    std::vector<Field> native;
    std::vector<Field> custom;
    for (const Field& field : req.fields) {
        if (AsfIsPropertyKey(field.name)) {
            native.push_back(Field{field.name, AsfJoined(field.name, field.values)});
        } else {
            custom.push_back(field);
        }
    }
    tag->setProperties(ToProperties(native, HiddenOf(tag->properties())));

    // Custom fields are Unicode attributes whose name no property covers. An attribute that exists under another
    // spelling of the name is updated in place.
    std::map<std::wstring, std::vector<TagLib::String>> existing;
    const TagLib::ASF::AttributeListMap attributes = tag->attributeListMap();
    for (auto it = attributes.begin(); it != attributes.end(); ++it) {
        const std::wstring name = NormalizeFieldName(it->first.toWString());
        const bool text = !it->second.isEmpty() && std::all_of(it->second.begin(), it->second.end(), [](const TagLib::ASF::Attribute& a) {
                              return a.type() == TagLib::ASF::Attribute::UnicodeType;
                          });
        if (!name.empty() && text && !AsfMapsToProperty(it->first) && !AsfIsPropertyKey(name)) {
            existing[name].push_back(it->first);
        }
    }
    for (const auto& [name, spellings] : existing) {
        if (std::none_of(custom.begin(), custom.end(), [&](const Field& c) { return c.name == name; })) {
            for (const TagLib::String& spelling : spellings) {
                tag->removeItem(spelling);
            }
        }
    }
    for (const Field& field : custom) {
        const TagLib::String upper(field.name);
        if (AsfMapsToProperty(upper)) {
            continue;
        }
        const auto it = existing.find(field.name);
        const TagLib::String name = it != existing.end() ? it->second.front() : upper;
        if (it != existing.end()) {
            for (const TagLib::String& spelling : it->second) {
                tag->removeItem(spelling);
            }
        }
        for (const std::wstring& value : field.values) {
            tag->addAttribute(name, TagLib::ASF::Attribute(TagLib::String(value)));
        }
    }
    SetPictures(*tag, req.pictures);
}

void ApplyMatroska(Doc& doc, const Request& req) {
    auto& f = As<TagLib::Matroska::File>(doc);
    SetFields(*f.tag(true), req.fields);

    // A Matroska picture is an attached file: its type travels in the file name, its UID is derived from the bytes so
    // that writing the same pictures twice gives the same file.
    const TagLib::List<TagLib::VariantMap> current = f.complexProperties("PICTURE");
    TagLib::List<TagLib::VariantMap> list;
    std::set<std::wstring> names;
    for (const Picture& p : req.pictures) {
        TagLib::VariantMap m;
        m.insert("data", TagLib::ByteVector(reinterpret_cast<const char*>(p.data.data()), static_cast<unsigned int>(p.data.size())));
        m.insert("mimeType", TagLib::String(p.mime));
        m.insert("description", TagLib::String(p.description));
        const std::wstring fileName = PictureFileName(p.type, SniffImage(p.data).kind, names);
        m.insert("fileName", TagLib::String(fileName));
        unsigned long long uid = 1469598103934665603ull;
        for (const std::uint8_t byte : p.data) {
            uid = (uid ^ byte) * 1099511628211ull;
        }
        for (const wchar_t c : fileName) {
            uid = (uid ^ static_cast<unsigned long long>(c)) * 1099511628211ull;
        }
        for (const TagLib::VariantMap& old : current) {
            const TagLib::ByteVector oldData = old.value("data").toByteVector();
            if (oldData.size() == p.data.size() && FromTag(old.value("fileName").toString()) == fileName &&
                std::equal(p.data.begin(), p.data.end(), oldData.begin(), [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); })) {
                uid = old.value("uid", 0ull).toULongLong();
            }
        }
        m.insert("uid", uid == 0 ? 1ull : uid);
        list.append(m);
    }
    f.setComplexProperties("PICTURE", list);
}

// MP4 keeps numbers as numbers and refuses names it cannot write: a field is applied only when its item reads back as
// requested.
bool Mp4MakeItem(const Field& field, const TagLib::String* existingKey, TagLib::String& key, TagLib::MP4::Item& item) {
    static const TagLib::String prefix("----:com.apple.iTunes:");
    if (field.name.find(L':') != std::wstring::npos) {
        return false;
    }
    const TagLib::MP4::ItemFactory* factory = TagLib::MP4::ItemFactory::instance();
    const TagLib::String property(field.name);
    TagLib::ByteVector name = factory->nameForPropertyKey(property);
    if (name.isEmpty()) {
        name = (prefix + property).data(TagLib::String::UTF8);
        item = TagLib::MP4::Item(ToStringList(field.values));
    } else {
        item = factory->itemFromProperty(property, ToStringList(field.values)).second;
        if (!item.isValid()) {
            return false;
        }
    }
    const auto back = factory->itemToProperty(name, item);
    Field readBack{field.name, {}};
    for (const TagLib::String& v : back.second) {
        readBack.values.push_back(FromTag(v));
    }
    if (back.first.isEmpty() || !FieldMatches(Kind::Mp4, field, readBack)) {
        return false;
    }
    key = existingKey != nullptr ? *existingKey : TagLib::String(name, TagLib::String::Latin1);
    return true;
}

void ApplyMp4(Doc& doc, const Request& req) {
    auto& f = As<TagLib::MP4::File>(doc);
    TagLib::MP4::Tag* tag = f.tag();
    const TagLib::MP4::ItemFactory* factory = TagLib::MP4::ItemFactory::instance();

    // Items are matched by property name: an atom the editor does not show (unknown, covr, free-form of another
    // application) has no name here and stays untouched.
    struct Entry {
        TagLib::String key;
        std::wstring name;
    };
    std::vector<Entry> entries;
    for (const auto& [key, item] : tag->itemMap()) {
        const auto property = factory->itemToProperty(key.data(TagLib::String::Latin1), item);
        if (property.first.isEmpty()) {
            continue;
        }
        const std::wstring name = Upper(property.first.toWString());
        if (NormalizeFieldName(name) == name) {
            entries.push_back(Entry{key, name});
        }
    }
    std::set<std::wstring> handled;
    for (const Entry& e : entries) {
        const auto want = std::find_if(req.fields.begin(), req.fields.end(), [&](const Field& f2) { return f2.name == e.name; });
        if (want == req.fields.end() || !handled.insert(e.name).second) {
            tag->removeItem(e.key);
            continue;
        }
        TagLib::String key;
        TagLib::MP4::Item item;
        if (Mp4MakeItem(*want, &e.key, key, item)) {
            tag->setItem(key, item);
        }
    }
    for (const Field& field : req.fields) {
        TagLib::String key;
        TagLib::MP4::Item item;
        if (handled.count(field.name) == 0 && Mp4MakeItem(field, nullptr, key, item)) {
            tag->setItem(key, item);
        }
    }

    std::vector<Picture> covers;
    const auto storable = [](const Picture& p) { return p.mime == L"image/jpeg" || p.mime == L"image/png" || p.mime == L"image/gif" || p.mime == L"image/bmp"; };
    std::copy_if(req.pictures.begin(), req.pictures.end(), std::back_inserter(covers), storable);
    if (covers.empty()) {
        tag->removeItem("covr");
    } else {
        SetPictures(*tag, covers);
    }
}

Touched Apply(Doc& doc, const Request& req, const Model& cur, bool forceV4) {
    Touched touched;
    switch (doc.kind) {
    case Kind::Mpeg: return ApplyMpeg(doc, req, cur, forceV4);
    case Kind::Flac: ApplyFlac(doc, req, cur); break;
    case Kind::OggVorbis:
    case Kind::OggOpus:
    case Kind::OggSpeex:
    case Kind::OggFlac: ApplyXiph(doc, req); break;
    case Kind::Mp4: ApplyMp4(doc, req); break;
    case Kind::Asf: ApplyAsf(doc, req); break;
    case Kind::Wav: return ApplyWav(doc, req, forceV4);
    case Kind::Aiff: {
        TagLib::ID3v2::Tag* tag = As<TagLib::RIFF::AIFF::File>(doc).tag();
        touched.id3v2 = true;
        touched.version = Id3Version(tag, req, forceV4);
        ApplyId3Container(*tag, req);
        break;
    }
    case Kind::Dsf: {
        TagLib::ID3v2::Tag* tag = As<TagLib::DSF::File>(doc).tag();
        touched.id3v2 = true;
        touched.version = Id3Version(tag, req, forceV4);
        ApplyId3Container(*tag, req);
        break;
    }
    case Kind::Dsdiff: {
        TagLib::ID3v2::Tag* tag = As<TagLib::DSDIFF::File>(doc).ID3v2Tag(true);
        touched.id3v2 = true;
        touched.version = Id3Version(tag, req, forceV4);
        ApplyId3Container(*tag, req);
        break;
    }
    case Kind::TrueAudio: ApplyTrueAudio(doc, req); break;
    case Kind::Ape: ApplyApeFamily(As<TagLib::APE::File>(doc), req); break;
    case Kind::WavPack: ApplyApeFamily(As<TagLib::WavPack::File>(doc), req); break;
    case Kind::Mpc: ApplyApeFamily(As<TagLib::MPC::File>(doc), req); break;
    case Kind::Matroska: ApplyMatroska(doc, req); break;
    default: Throw(Status::Unsupported, L"no tag support for this format");
    }
    return touched;
}

// TagLib creates the Vorbis comment of a FLAC that has none while saving, and copies the year and the track of the other
// tags into it first: a DATE, YEAR or TRACKNUMBER that does not start with a digit is deleted by that. Saving the empty
// comment first makes the block exist, and the second save leaves the fields alone.
bool SaveFlac(TagLib::FLAC::File& f) {
    if (!f.hasXiphComment()) {
        TagLib::Ogg::XiphComment* xiph = f.xiphComment(true);
        const TagLib::PropertyMap wanted = xiph->properties();
        xiph->removeAllFields();
        if (!f.save()) {
            return false;
        }
        xiph->setProperties(wanted);
    }
    return f.save();
}

void SaveDoc(Doc& doc, const Touched& touched) {
    bool ok = false;
    switch (doc.kind) {
    case Kind::Flac: ok = SaveFlac(As<TagLib::FLAC::File>(doc)); break;
    case Kind::Mpeg: {
        using File = TagLib::MPEG::File;
        const int mask = (touched.id3v2 ? File::ID3v2 : 0) | (touched.id3v1 ? File::ID3v1 : 0) | (touched.ape ? File::APE : 0);
        ok = As<File>(doc).save(mask, TagLib::File::StripNone, touched.version, TagLib::File::DoNotDuplicate);
        break;
    }
    case Kind::Wav: {
        using File = TagLib::RIFF::WAV::File;
        const int mask = (touched.id3v2 ? File::ID3v2 : 0) | (touched.info ? File::Info : 0);
        ok = As<File>(doc).save(static_cast<File::TagTypes>(mask), TagLib::File::StripNone, touched.version);
        break;
    }
    case Kind::Aiff: ok = As<TagLib::RIFF::AIFF::File>(doc).save(touched.version); break;
    case Kind::Dsf: ok = As<TagLib::DSF::File>(doc).save(touched.version); break;
    case Kind::Dsdiff:
        ok = As<TagLib::DSDIFF::File>(doc).save(TagLib::DSDIFF::File::ID3v2, TagLib::File::StripNone, touched.version);
        break;
    default: ok = doc.file->save(); break;
    }
    if (!ok || doc.stream->Failed()) {
        Throw(Status::Failed, doc.stream->Failed() ? L"write error while saving the tags" : L"TagLib could not save the tags");
    }
}

// What a tag write must not change, as a 64-bit digest: the audio, or everything but the tag containers. Empty when
// the layout is not understood, in which case only the readings of both files are compared.
class Hasher {
public:
    void Add(const void* data, size_t length) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        length_ += length;
        while (length > 0 && fill_ != 0) {
            tail_[fill_++] = *p++;
            --length;
            if (fill_ == 8) {
                Mix(Load(tail_));
                fill_ = 0;
            }
        }
        for (; length >= 8; p += 8, length -= 8) {
            Mix(Load(p));
        }
        while (length > 0) {
            tail_[fill_++] = *p++;
            --length;
        }
    }

    void Number(std::uint64_t value) { Add(&value, sizeof(value)); }

    std::uint64_t Value() const {
        Hasher done = *this;
        std::uint64_t last = 0;
        std::memcpy(&last, tail_, fill_);
        done.Mix(last ^ (static_cast<std::uint64_t>(fill_) << 56));
        done.Mix(length_);
        return done.state_;
    }

private:
    static std::uint64_t Load(const std::uint8_t* p) {
        std::uint64_t v = 0;
        std::memcpy(&v, p, 8);
        return v;
    }
    void Mix(std::uint64_t word) {
        state_ = (state_ ^ word) * 0x9E3779B97F4A7C15ull;
        state_ ^= state_ >> 32;
    }

    std::uint64_t state_ = 0xCBF29CE484222325ull;
    std::uint64_t length_ = 0;
    std::uint8_t tail_[8] = {};
    unsigned fill_ = 0;
};

using Digest = std::optional<std::uint64_t>;

constexpr int kMaxWalk = 200000; // boxes, chunks, pages or elements visited in one file

bool ReadExact(FileStream& s, std::int64_t at, void* out, size_t length) { return s.ReadAt(at, out, length) == length; }

bool HashRange(FileStream& s, Hasher& hasher, std::int64_t from, std::int64_t to) {
    if (to <= from) {
        return true;
    }
    std::vector<std::uint8_t> buffer(static_cast<size_t>(std::min<std::int64_t>(kCopyChunk, to - from)));
    while (from < to) {
        const size_t n = static_cast<size_t>(std::min<std::int64_t>(static_cast<std::int64_t>(buffer.size()), to - from));
        if (!ReadExact(s, from, buffer.data(), n)) {
            return false;
        }
        hasher.Add(buffer.data(), n);
        from += static_cast<std::int64_t>(n);
    }
    return true;
}

std::int64_t SkipId3v2(FileStream& s) {
    std::uint8_t h[10] = {};
    if (ReadExact(s, 0, h, sizeof(h)) && IsId3Header(h)) {
        return std::min(Id3Size(h), s.Size());
    }
    return 0;
}

std::int64_t TrimId3v1(FileStream& s, std::int64_t begin, std::int64_t end) {
    std::uint8_t h[3] = {};
    if (end - begin >= 128 && ReadExact(s, end - 128, h, 3) && std::memcmp(h, "TAG", 3) == 0) {
        return end - 128;
    }
    return end;
}

// MP3, TrueAudio, APE, WavPack, Musepack: the audio lies between an ID3v2 tag and the APEv2 and ID3v1 tags.
Digest StreamDigest(FileStream& s) {
    const std::int64_t begin = SkipId3v2(s);
    std::int64_t end = TrimId3v1(s, begin, s.Size());
    std::uint8_t footer[32] = {};
    if (end - begin >= 32 && ReadExact(s, end - 32, footer, sizeof(footer)) && std::memcmp(footer, "APETAGEX", 8) == 0) {
        const std::int64_t total = static_cast<std::int64_t>(Le32(footer + 12)) + ((Le32(footer + 20) & 0x80000000u) != 0 ? 32 : 0);
        if (total >= 32 && total <= end - begin) {
            end -= total;
        }
    }
    Hasher hasher;
    if (!HashRange(s, hasher, begin, end)) {
        return std::nullopt;
    }
    return hasher.Value();
}

Digest FlacDigest(FileStream& s) {
    const std::int64_t size = s.Size();
    std::int64_t at = SkipId3v2(s);
    std::uint8_t h[4] = {};
    if (!ReadExact(s, at, h, 4) || !Tag4(h, "fLaC")) {
        return std::nullopt;
    }
    at += 4;
    for (int i = 0; i < kMaxWalk; ++i) {
        if (!ReadExact(s, at, h, 4)) {
            return std::nullopt;
        }
        at += 4 + ((h[1] << 16) | (h[2] << 8) | h[3]);
        if (at > size) {
            return std::nullopt;
        }
        if ((h[0] & 0x80) != 0) {
            Hasher hasher;
            if (!HashRange(s, hasher, at, TrimId3v1(s, at, size))) {
                return std::nullopt;
            }
            return hasher.Value();
        }
    }
    return std::nullopt;
}

// Pages after the one that ends the header packets of the first stream; sequence numbers and checksums are left out
// because re-paging the headers renumbers and re-checksums every page.
Digest OggDigest(FileStream& s, Kind kind) {
    const std::int64_t size = s.Size();
    int needed = kind == Kind::OggVorbis ? 3 : 2;
    int completed = 0;
    std::uint32_t serial = 0;
    std::int64_t at = 0;
    std::int64_t audio = -1;
    std::uint8_t h[27] = {};
    std::uint8_t table[255] = {};
    for (int i = 0; i < kMaxWalk && audio < 0; ++i) {
        if (!ReadExact(s, at, h, sizeof(h)) || !Tag4(h, "OggS") || !ReadExact(s, at + 27, table, h[26])) {
            return std::nullopt;
        }
        std::int64_t body = 0;
        for (int k = 0; k < h[26]; ++k) {
            body += table[k];
        }
        if (i == 0) {
            serial = Le32(h + 14);
            if (kind == Kind::OggFlac) {
                std::uint8_t id[9] = {};
                if (!ReadExact(s, at + 27 + h[26], id, sizeof(id)) || h[26] == 0) {
                    return std::nullopt;
                }
                needed = 1 + ((id[7] << 8) | id[8]);
                if (needed == 1) {
                    return std::nullopt;
                }
            }
        }
        const std::int64_t next = at + 27 + h[26] + body;
        if (next > size) {
            return std::nullopt;
        }
        if (Le32(h + 14) == serial) {
            for (int k = 0; k < h[26]; ++k) {
                if (table[k] < 255 && ++completed == needed) {
                    if (k + 1 != h[26]) {
                        return std::nullopt;
                    }
                    audio = next;
                    break;
                }
            }
        }
        at = next;
    }
    if (audio < 0) {
        return std::nullopt;
    }
    Hasher hasher;
    std::vector<std::uint8_t> bodyBytes;
    for (at = audio; at < size;) {
        const bool page = ReadExact(s, at, h, sizeof(h)) && Tag4(h, "OggS") && ReadExact(s, at + 27, table, h[26]);
        std::int64_t body = 0;
        for (int k = 0; page && k < h[26]; ++k) {
            body += table[k];
        }
        if (!page || at + 27 + h[26] + body > size) {
            return HashRange(s, hasher, at, size) ? Digest(hasher.Value()) : std::nullopt;
        }
        hasher.Add(h, 18);
        hasher.Add(h + 26, 1);
        hasher.Add(table, h[26]);
        bodyBytes.resize(static_cast<size_t>(body));
        if (!ReadExact(s, at + 27 + h[26], bodyBytes.data(), bodyBytes.size())) {
            return std::nullopt;
        }
        hasher.Add(bodyBytes.data(), bodyBytes.size());
        at += 27 + h[26] + body;
    }
    return hasher.Value();
}

struct Box {
    std::int64_t begin = 0; // first byte of the content
    std::int64_t end = 0;
    std::uint32_t type = 0;
};

bool NextBox(FileStream& s, std::int64_t at, std::int64_t limit, Box& box) {
    std::uint8_t h[16] = {};
    const size_t n = s.ReadAt(at, h, sizeof(h));
    if (n < 8 || at >= limit) {
        return false;
    }
    std::uint64_t size = Be32(h);
    std::int64_t header = 8;
    if (size == 1) {
        if (n < 16) {
            return false;
        }
        size = Be64(h + 8);
        header = 16;
    } else if (size == 0) {
        size = static_cast<std::uint64_t>(limit - at);
    }
    if (size < static_cast<std::uint64_t>(header)) {
        return false;
    }
    box.type = Be32(h + 4);
    box.begin = at + header;
    box.end = static_cast<std::int64_t>(std::min<std::uint64_t>(static_cast<std::uint64_t>(limit), static_cast<std::uint64_t>(at) + size));
    return true;
}

constexpr std::uint32_t BoxType(const char (&name)[5]) {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(name[0])) << 24) | (static_cast<std::uint32_t>(static_cast<unsigned char>(name[1])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(name[2])) << 8) | static_cast<std::uint32_t>(static_cast<unsigned char>(name[3]));
}

// The first bytes at the position of each chunk of the sample tables: they prove that the offsets still point at the
// audio after the moov box grew or shrank.
bool HashChunkHeads(FileStream& s, Hasher& hasher, std::int64_t begin, std::int64_t end, int depth) {
    Box box;
    for (std::int64_t at = begin; at < end && NextBox(s, at, end, box); at = box.end) {
        if (box.type == BoxType("trak") || box.type == BoxType("mdia") || box.type == BoxType("minf") || box.type == BoxType("stbl")) {
            if (depth < 8 && !HashChunkHeads(s, hasher, box.begin, box.end, depth + 1)) {
                return false;
            }
        } else if (box.type == BoxType("stco") || box.type == BoxType("co64")) {
            const bool wide = box.type == BoxType("co64");
            std::uint8_t h[8] = {};
            if (!ReadExact(s, box.begin, h, sizeof(h))) {
                return false;
            }
            const std::uint64_t count = Be32(h + 4);
            const std::int64_t entry = wide ? 8 : 4;
            if (static_cast<std::int64_t>(count) * entry > box.end - box.begin - 8) {
                return false;
            }
            const std::uint64_t stride = count / 4096 + 1;
            hasher.Number(count);
            for (std::uint64_t i = 0; i < count; i += stride) {
                std::uint8_t offset[8] = {};
                if (!ReadExact(s, box.begin + 8 + static_cast<std::int64_t>(i) * entry, offset, static_cast<size_t>(entry))) {
                    return false;
                }
                const std::uint64_t position = wide ? Be64(offset) : Be32(offset);
                std::uint8_t head[16] = {};
                const size_t got = position < static_cast<std::uint64_t>(s.Size()) ? s.ReadScattered(static_cast<std::int64_t>(position), head, sizeof(head)) : 0;
                hasher.Add(head, got);
                hasher.Number(got);
            }
        }
    }
    return true;
}

Digest Mp4Digest(FileStream& s) {
    constexpr std::int64_t kWhole = 512ll << 20;
    constexpr std::int64_t kEdge = 4ll << 20;
    const std::int64_t size = s.Size();
    std::vector<Box> media;
    std::vector<Box> movies;
    std::int64_t mediaBytes = 0;
    Box box;
    int boxes = 0;
    for (std::int64_t at = 0; at < size && NextBox(s, at, size, box); at = box.end) {
        if (++boxes > kMaxWalk) {
            return std::nullopt;
        }
        if (box.type == BoxType("mdat")) {
            media.push_back(box);
            mediaBytes += box.end - box.begin;
        } else if (box.type == BoxType("moov")) {
            movies.push_back(box);
        }
    }
    Hasher hasher;
    for (const Box& m : movies) {
        if (!HashChunkHeads(s, hasher, m.begin, m.end, 0)) {
            return std::nullopt;
        }
    }
    for (const Box& m : media) {
        hasher.Number(static_cast<std::uint64_t>(m.end - m.begin));
        const bool whole = mediaBytes <= kWhole || m.end - m.begin <= 2 * kEdge;
        const bool ok = whole ? HashRange(s, hasher, m.begin, m.end)
                              : HashRange(s, hasher, m.begin, m.begin + kEdge) && HashRange(s, hasher, m.end - kEdge, m.end);
        if (!ok) {
            return std::nullopt;
        }
    }
    return hasher.Value();
}

struct IffLayout {
    bool bigEndian;
    int sizeBytes;
    std::int64_t first;
};

// Calls visit(id, bodyBegin, bodyEnd) for each chunk; false from visit stops the walk.
template <class Visit>
bool WalkIff(FileStream& s, const IffLayout& layout, std::int64_t begin, std::int64_t end, Visit&& visit) {
    const std::int64_t header = 4 + layout.sizeBytes;
    int chunks = 0;
    for (std::int64_t at = begin; at + header <= end; ) {
        std::uint8_t h[12] = {};
        if (++chunks > kMaxWalk || !ReadExact(s, at, h, static_cast<size_t>(header))) {
            return false;
        }
        std::uint64_t length = 0;
        if (layout.sizeBytes == 8) {
            length = Be64(h + 4);
        } else {
            length = layout.bigEndian ? Be32(h + 4) : Le32(h + 4);
        }
        if (length > static_cast<std::uint64_t>(end - at - header)) {
            length = static_cast<std::uint64_t>(end - at - header);
        }
        const std::int64_t body = at + header;
        if (!visit(h, body, body + static_cast<std::int64_t>(length))) {
            return false;
        }
        at = body + static_cast<std::int64_t>(length + (length & 1));
    }
    return true;
}

// Chunks are hashed one by one and added up: TagLib moves and re-appends some of them.
Digest IffDigest(FileStream& s, Kind kind) {
    const IffLayout layout = kind == Kind::Wav     ? IffLayout{false, 4, 12}
                             : kind == Kind::Aiff  ? IffLayout{true, 4, 12}
                                                   : IffLayout{true, 8, 16};
    std::uint64_t sum = 0;
    std::uint64_t count = 0;
    bool ok = true;
    const auto hashChunk = [&](const std::uint8_t* id, std::int64_t begin, std::int64_t end) {
        Hasher hasher;
        hasher.Add(id, 4);
        ok = HashRange(s, hasher, begin, end);
        sum += hasher.Value();
        ++count;
        return ok;
    };
    const auto isTag = [](const std::uint8_t* id) { return Tag4(id, "ID3 ") || Tag4(id, "id3 "); };
    const bool walked = WalkIff(s, layout, layout.first, s.Size(), [&](const std::uint8_t* id, std::int64_t begin, std::int64_t end) {
        if (isTag(id) || (kind == Kind::Dsdiff && Tag4(id, "DIIN"))) {
            return true;
        }
        if (kind == Kind::Wav && Tag4(id, "LIST")) {
            std::uint8_t form[4] = {};
            if (ReadExact(s, begin, form, 4) && Tag4(form, "INFO")) {
                return true;
            }
        }
        if (kind == Kind::Dsdiff && Tag4(id, "PROP")) {
            return WalkIff(s, layout, begin + 4, end, [&](const std::uint8_t* inner, std::int64_t b, std::int64_t e) {
                return isTag(inner) || hashChunk(inner, b, e);
            });
        }
        return hashChunk(id, begin, end);
    });
    if (!walked || !ok) {
        return std::nullopt;
    }
    Hasher total;
    total.Number(sum);
    total.Number(count);
    return total.Value();
}

Digest DsfDigest(FileStream& s) {
    std::uint8_t h[28] = {};
    if (!ReadExact(s, 0, h, sizeof(h))) {
        return std::nullopt;
    }
    const std::uint64_t metadata = Le64(h + 20);
    const std::int64_t end = metadata > 0 && metadata < static_cast<std::uint64_t>(s.Size()) ? static_cast<std::int64_t>(metadata) : s.Size();
    Hasher hasher;
    return HashRange(s, hasher, 28, end) ? Digest(hasher.Value()) : std::nullopt;
}

Digest AsfDigest(FileStream& s) {
    std::uint8_t h[24] = {};
    if (!ReadExact(s, 0, h, sizeof(h))) {
        return std::nullopt;
    }
    const std::uint64_t header = Le64(h + 16);
    if (header < 30 || header > static_cast<std::uint64_t>(s.Size())) {
        return std::nullopt;
    }
    Hasher hasher;
    return HashRange(s, hasher, static_cast<std::int64_t>(header), s.Size()) ? Digest(hasher.Value()) : std::nullopt;
}

bool ReadVint(FileStream& s, std::int64_t& at, std::uint64_t& value, bool keepMarker, bool& unknown) {
    std::uint8_t first = 0;
    if (!ReadExact(s, at, &first, 1) || first == 0) {
        return false;
    }
    int length = 1;
    while ((first & (0x80 >> (length - 1))) == 0) {
        ++length;
    }
    std::uint8_t bytes[8] = {};
    if (!ReadExact(s, at, bytes, static_cast<size_t>(length))) {
        return false;
    }
    value = keepMarker ? bytes[0] : (bytes[0] & (0xFFu >> length));
    bool allOnes = (bytes[0] & (0xFFu >> length)) == (0xFFu >> length);
    for (int i = 1; i < length; ++i) {
        value = (value << 8) | bytes[i];
        allOnes = allOnes && bytes[i] == 0xFF;
    }
    unknown = allOnes && !keepMarker;
    at += length;
    return true;
}

// Tracks and clusters, one by one and added up; the elements TagLib rewrites (SeekHead, Tags, Attachments, Cues...)
// are left out.
Digest MatroskaDigest(FileStream& s) {
    std::uint64_t sum = 0;
    std::uint64_t count = 0;
    int elements = 0;
    const auto walk = [&](auto&& self, std::int64_t at, std::int64_t end, bool segment) -> bool {
        while (at < end) {
            std::uint64_t id = 0;
            std::uint64_t length = 0;
            bool unknownId = false;
            bool unknown = false;
            if (++elements > kMaxWalk || !ReadVint(s, at, id, true, unknownId) || !ReadVint(s, at, length, false, unknown)) {
                return false;
            }
            const std::int64_t body = at;
            const std::int64_t last = unknown ? end : static_cast<std::int64_t>(std::min<std::uint64_t>(length, static_cast<std::uint64_t>(end - body))) + body;
            if (id == 0x18538067u) {
                if (!self(self, body, last, true)) {
                    return false;
                }
            } else if (segment && (id == 0x1654AE6Bu || id == 0x1F43B675u)) {
                if (unknown) {
                    return false;
                }
                Hasher hasher;
                hasher.Number(id);
                if (!HashRange(s, hasher, body, last)) {
                    return false;
                }
                sum += hasher.Value();
                ++count;
            }
            at = last;
        }
        return true;
    };
    if (!walk(walk, 0, s.Size(), false)) {
        return std::nullopt;
    }
    Hasher total;
    total.Number(sum);
    total.Number(count);
    return total.Value();
}

Digest PayloadDigest(Kind kind, FileStream& s) {
    switch (kind) {
    case Kind::Mpeg:
    case Kind::TrueAudio:
    case Kind::Ape:
    case Kind::WavPack:
    case Kind::Mpc: return StreamDigest(s);
    case Kind::Flac: return FlacDigest(s);
    case Kind::OggVorbis:
    case Kind::OggOpus:
    case Kind::OggSpeex:
    case Kind::OggFlac: return OggDigest(s, kind);
    case Kind::Mp4: return Mp4Digest(s);
    case Kind::Wav:
    case Kind::Aiff:
    case Kind::Dsdiff: return IffDigest(s, kind);
    case Kind::Dsf: return DsfDigest(s);
    case Kind::Asf: return AsfDigest(s);
    case Kind::Matroska: return MatroskaDigest(s);
    default: return std::nullopt;
    }
}

// Names a format keeps for something else (writing them as text would destroy the pictures or be taken for one) and
// strings the format cannot hold: the field is rejected, a field that already exists keeps its value.
void DropUnstorable(Kind kind, const Model& cur, Request& req) {
    const bool xiph = kind == Kind::Flac || kind == Kind::OggVorbis || kind == Kind::OggOpus || kind == Kind::OggSpeex || kind == Kind::OggFlac;
    const bool ape = kind == Kind::Ape || kind == Kind::WavPack || kind == Kind::Mpc || (kind == Kind::Mpeg && cur.fieldSource == 1);
    const auto reserved = [&](const std::wstring& name) {
        if (xiph) {
            return name == L"METADATA_BLOCK_PICTURE" || name == L"COVERART" || name == L"COVERARTMIME";
        }
        return ape && name.rfind(L"COVER ART", 0) == 0;
    };
    // The strings of the ASF content description object (title, author, copyright, description) have a 16-bit length:
    // TagLib writes a longer one without complaint and the objects that follow can no longer be read.
    const auto tooLong = [&](const Field& field) {
        if (kind != Kind::Asf || !IsJoinedByAsf(field.name)) {
            return false;
        }
        const std::vector<std::wstring> joined = AsfJoined(field.name, field.values);
        return std::any_of(joined.begin(), joined.end(), [](const std::wstring& v) { return v.size() > kAsfShortString; });
    };
    for (auto it = req.fields.begin(); it != req.fields.end();) {
        if (reserved(it->name)) {
            req.rejected.push_back(it->name);
            it = req.fields.erase(it);
        } else if (tooLong(*it)) {
            req.rejected.push_back(it->name);
            const auto old = std::find_if(cur.fields.begin(), cur.fields.end(), [&](const Field& f) { return f.name == it->name; });
            if (old != cur.fields.end()) {
                *it = *old;
                ++it;
            } else {
                it = req.fields.erase(it);
            }
        } else {
            ++it;
        }
    }
}

template <class F>
void Guarded(Doc& doc, Status onFault, const wchar_t* what, F&& body) {
    if (!TryGuarded(body)) {
        doc.Abandon();
        Throw(onFault, std::wstring(L"crash in TagLib while ") + what);
    }
}

Doc OpenDoc(const std::wstring& path, FileStream::Access access, Kind kind, const std::wstring& ext, bool properties) {
    Doc doc;
    doc.stream = std::make_unique<FileStream>(path, access);
    doc.kind = kind != Kind::None ? kind : Classify(*doc.stream, ext);
    Guarded(doc, Status::Unreadable, L"parsing the file", [&] { OpenFile(doc, properties); });
    return doc;
}

bool DeleteQuietly(const std::wstring& path) noexcept {
    for (int attempt = 0; attempt < 25; ++attempt) {
        if (DeleteFileW(path.c_str())) {
            return true;
        }
        const DWORD e = GetLastError();
        if (IsAbsentError(e)) {
            return true;
        }
        if (e == ERROR_ACCESS_DENIED) {
            SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        } else if (!IsSharingError(e)) {
            return false;
        }
        Sleep(20);
    }
    return false;
}

class TempFile {
public:
    TempFile() = default;
    explicit TempFile(std::wstring path) : path_(std::move(path)) {}
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    TempFile(TempFile&& other) noexcept : path_(std::exchange(other.path_, {})) {}
    TempFile& operator=(TempFile&& other) noexcept {
        if (this != &other) {
            Remove();
            path_ = std::exchange(other.path_, {});
        }
        return *this;
    }
    ~TempFile() { Remove(); }
    const std::wstring& Path() const { return path_; }
    void Remove() noexcept {
        if (!path_.empty()) {
            DeleteQuietly(path_);
            path_.clear();
        }
    }

private:
    std::wstring path_;
};

// Same folder as the file: the replacement never crosses a volume.
std::wstring SiblingName(const std::wstring& full, const wchar_t* suffix) {
    std::random_device device;
    static const wchar_t digits[] = L"0123456789abcdef";
    std::wstring name = L".mx-";
    for (int i = 0; i < 8; ++i) {
        const unsigned byte = device() & 0xFF;
        name += digits[byte >> 4];
        name += digits[byte & 15];
    }
    const size_t slash = full.find_last_of(L'\\');
    return (slash == std::wstring::npos ? std::wstring() : full.substr(0, slash + 1)) + name + suffix;
}

TempFile MakeCopy(const std::wstring& source) {
    for (int attempt = 0; attempt < 6; ++attempt) {
        const std::wstring name = SiblingName(source, L".tmp");
        if (CopyFileExW(source.c_str(), name.c_str(), nullptr, nullptr, nullptr, COPY_FILE_FAIL_IF_EXISTS)) {
            return TempFile(name);
        }
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) {
            continue;
        }
        DeleteQuietly(name);
        if (IsSharingError(e)) {
            Throw(Status::InUse, Win32Text(L"copy", e));
        }
        if (e == ERROR_ACCESS_DENIED || e == ERROR_WRITE_PROTECT || e == ERROR_CANNOT_MAKE) {
            Throw(Status::ReadOnly, Win32Text(L"cannot create a temporary file next to the original", e));
        }
        Throw(Status::Failed, Win32Text(L"copy", e));
    }
    Throw(Status::Failed, L"no free name for the temporary file");
}

std::wstring FinalPath(const FileStream& stream, const std::wstring& fallback) {
    std::wstring buffer(520, L'\0');
    DWORD n = GetFinalPathNameByHandleW(stream.Native(), buffer.data(), static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n >= buffer.size()) {
        buffer.assign(n + 1, L'\0');
        n = GetFinalPathNameByHandleW(stream.Native(), buffer.data(), static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    if (n == 0 || n >= buffer.size()) {
        return fallback;
    }
    buffer.resize(n);
    return buffer;
}

bool CopyCreationTime(const std::wstring& from, const std::wstring& to) {
    Handle source(CreateFileW(from.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr));
    Handle target(CreateFileW(to.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr));
    FILETIME created{};
    return source.valid() && target.valid() && GetFileTime(source.get(), &created, nullptr, nullptr) &&
           SetFileTime(target.get(), &created, nullptr, nullptr);
}

// ReplaceFile when the file system has it, else two renames; either way the original comes back if anything fails.
bool SwapFiles(const std::wstring& target, const std::wstring& edited, DWORD& error) {
    const DWORD attributes = GetFileAttributesW(target.c_str());
    const std::wstring backup = SiblingName(target, L".bak");
    const auto restore = [&] {
        if (GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(backup.c_str()) != INVALID_FILE_ATTRIBUTES &&
            !MoveFileExW(backup.c_str(), target.c_str(), 0)) {
            Throw(Status::Failed, L"the original file is kept as " + backup);
        }
    };
    if (ReplaceFileW(target.c_str(), edited.c_str(), backup.c_str(), REPLACEFILE_IGNORE_MERGE_ERRORS | REPLACEFILE_IGNORE_ACL_ERRORS, nullptr, nullptr)) {
        DeleteQuietly(backup);
        return true;
    }
    error = GetLastError();
    restore();
    if (error != ERROR_INVALID_FUNCTION && error != ERROR_NOT_SUPPORTED && error != ERROR_CALL_NOT_IMPLEMENTED && error != ERROR_INVALID_PARAMETER) {
        return false;
    }
    if (!MoveFileExW(target.c_str(), backup.c_str(), 0)) {
        error = GetLastError();
        return false;
    }
    if (!MoveFileExW(edited.c_str(), target.c_str(), 0)) {
        error = GetLastError();
        restore();
        return false;
    }
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        SetFileAttributesW(target.c_str(), attributes);
    }
    CopyCreationTime(backup, target);
    DeleteQuietly(backup);
    return true;
}

void ReplaceOriginal(const std::wstring& target, const std::wstring& edited) {
    DWORD error = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (SwapFiles(target, edited, error)) {
            return;
        }
        if (!IsSharingError(error)) {
            break;
        }
        Sleep(40);
    }
    const std::wstring detail = Win32Text(L"replacing the original", error);
    if (IsSharingError(error) || error == ERROR_UNABLE_TO_REMOVE_REPLACED || error == ERROR_USER_MAPPED_FILE) {
        Throw(Status::InUse, detail);
    }
    if (error == ERROR_ACCESS_DENIED) {
        // A file another program holds without sharing deletion also answers "access denied".
        Handle probe(CreateFileW(target.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr));
        Throw(!probe.valid() && IsSharingError(GetLastError()) ? Status::InUse : Status::ReadOnly, detail);
    }
    Throw(error == ERROR_WRITE_PROTECT ? Status::ReadOnly : Status::Failed, detail);
}

struct Original {
    std::wstring path;
    Kind kind = Kind::None;
    std::wstring ext;
    Model model;
    Digest digest;
    AudioProperties audio;
};

struct Checked {
    Model after;
    std::vector<std::wstring> rejected;
    bool unchanged = false; // reads exactly like the original
};

// Re-reads a file that was just written and compares it with what was asked and with the original audio.
Checked CheckFile(const Original& o, const Request& req, const std::wstring& path) {
    Checked out;
    AudioProperties audio;
    Digest digest;
    try {
        Doc doc;
        for (int attempt = 0;; ++attempt) {
            try {
                doc = OpenDoc(path, FileStream::Access::Read, o.kind, o.ext, true);
                break;
            } catch (const Error& e) {
                if (e.status != Status::InUse || attempt >= 20) {
                    throw;
                }
                Sleep(25);
            }
        }
        Guarded(doc, Status::Unreadable, L"reading the result", [&] {
            out.after = ReadModel(doc, true);
            audio = AudioOf(doc);
        });
        digest = PayloadDigest(o.kind, *doc.stream);
    } catch (const Error& e) {
        Throw(Status::Failed, L"the result cannot be read back: " + e.detail);
    }
    if (o.digest) {
        if (digest != o.digest) {
            Throw(Status::Failed, digest ? L"the audio data of the result differs from the original" : L"the layout of the result is not understood");
        }
    } else if (audio.sampleRate != o.audio.sampleRate || audio.channels != o.audio.channels || std::abs(audio.lengthMs - o.audio.lengthMs) > 2) {
        Throw(Status::Failed, L"the audio properties of the result differ from the original");
    }
    out.rejected = RejectedBy(o.kind, req, out.after);
    out.unchanged = SameModel(o.model, out.after, o.kind == Kind::Asf);
    return out;
}

struct Edited {
    TempFile file;
    Checked checked;
    bool versionThree = false; // an ID3v2.3 tag was written
};

Edited EditCopy(const Original& o, const Request& req, bool forceV4) {
    Edited out;
    TempFile copy = MakeCopy(o.path);
    {
        Doc doc = OpenDoc(copy.Path(), FileStream::Access::Exclusive, o.kind, o.ext, false);
        Touched touched;
        Guarded(doc, Status::Failed, L"editing the tags", [&] {
            touched = Apply(doc, req, o.model, forceV4);
            SaveDoc(doc, touched);
        });
        out.versionThree = touched.id3v2 && touched.version == TagLib::ID3v2::v3;
        doc.file.reset();
        if (!doc.stream->Flush()) {
            Throw(Status::Failed, L"cannot flush the edited copy");
        }
        doc.stream->Close();
    }
    out.checked = CheckFile(o, req, copy.Path());
    out.file = std::move(copy);
    return out;
}

// Above kInPlaceBytes a copy costs too much: the file itself is edited, with the same checks afterwards.
Checked EditInPlace(const Original& o, const Request& req) {
    bool started = false;
    try {
        Doc doc = OpenDoc(o.path, FileStream::Access::Shared, o.kind, o.ext, false);
        Touched touched;
        Guarded(doc, Status::Failed, L"editing the tags", [&] {
            touched = Apply(doc, req, o.model, false);
            started = true;
            SaveDoc(doc, touched);
        });
        doc.file.reset();
        if (!doc.stream->Flush()) {
            Throw(Status::Failed, L"cannot flush the file");
        }
        doc.stream->Close();
        return CheckFile(o, req, o.path);
    } catch (const Error& e) {
        if (!started || e.status == Status::InUse || e.status == Status::ReadOnly) {
            throw;
        }
        Throw(Status::Failed, e.detail + L" (the file was edited in place and may be damaged)");
    }
}

struct Outcome {
    Status status = Status::Ok;
    std::wstring detail;
};

template <class F>
Outcome Run(F&& body) {
    Outcome outcome;
    try {
        body();
    } catch (const Error& e) {
        outcome.status = e.status;
        outcome.detail = e.detail;
    } catch (const std::bad_alloc&) {
        outcome.status = Status::Failed;
        outcome.detail = L"out of memory";
    } catch (const std::exception& e) {
        outcome.status = Status::Failed;
        outcome.detail = L"unexpected error: " + Widen(e.what());
    } catch (...) {
        outcome.status = Status::Failed;
        outcome.detail = L"unexpected error";
    }
    return outcome;
}

// One writer at a time per file, across threads and across the processes of the session: two replacements racing for the
// same name fail in ways ReplaceFile cannot always undo.
class WriteLock {
public:
    explicit WriteLock(const std::wstring& full) {
        std::wstring key = full;
        Handle probe(CreateFileW(full.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr));
        if (probe.valid()) {
            wchar_t buffer[1024];
            const DWORD n = GetFinalPathNameByHandleW(probe.get(), buffer, 1024, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            if (n > 0 && n < 1024) {
                key.assign(buffer, n);
            }
        }
        CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
        std::uint64_t hash = 14695981039346656037ull;
        for (const wchar_t c : key) {
            hash = (hash ^ c) * 1099511628211ull;
        }
        wchar_t name[64];
        swprintf_s(name, L"Local\\MaximusAudioTags-%016llx", hash);
        mutex_ = Handle(CreateMutexW(nullptr, FALSE, name));
        if (!mutex_.valid()) {
            return;
        }
        const DWORD waited = WaitForSingleObject(mutex_.get(), kLockWaitMs);
        if (waited == WAIT_TIMEOUT) {
            Throw(Status::InUse, L"another write of the same file is still running");
        }
        held_ = waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED;
    }
    WriteLock(const WriteLock&) = delete;
    WriteLock& operator=(const WriteLock&) = delete;
    ~WriteLock() {
        if (held_) {
            ReleaseMutex(mutex_.get());
        }
    }

private:
    static constexpr DWORD kLockWaitMs = 60000;
    Handle mutex_;
    bool held_ = false;
};

DWORD StatOrThrow(const std::wstring& full) {
    const DWORD attributes = GetFileAttributesW(full.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD e = GetLastError();
        Throw(IsAbsentError(e) ? Status::NotFound : OpenFailure(e, false), Win32Text(L"stat", e));
    }
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        Throw(Status::NotFound, L"a folder, not a file");
    }
    return attributes;
}

void ReadImpl(const std::filesystem::path& path, Info& info, const ReadOptions& options, bool firstPictureOnly) {
    const std::wstring full = FullPath(path);
    const DWORD attributes = StatOrThrow(full);
    const std::wstring ext = Extension(path);
    Doc doc = OpenDoc(full, FileStream::Access::Read, Kind::None, ext, options.audio);
    Model model;
    Guarded(doc, Status::Unreadable, L"reading the tags", [&] {
        model = ReadModel(doc, options.pictures, firstPictureOnly);
        info.format = FormatName(doc, ext);
        if (options.audio) {
            info.audio = AudioOf(doc);
        }
    });
    info.fields = std::move(model.fields);
    info.pictures = std::move(model.pictures);
    info.readOnly = (attributes & FILE_ATTRIBUTE_READONLY) != 0;
}

void WriteImpl(const std::filesystem::path& path, const Info& info, WriteResult& result) {
    Request req = Normalize(info);
    const std::wstring full = FullPath(path);
    StatOrThrow(full);
    const WriteLock lock(full);

    Original o;
    o.ext = Extension(path);
    std::int64_t size = 0;
    {
        Doc doc = OpenDoc(full, FileStream::Access::Read, Kind::None, o.ext, true);
        o.kind = doc.kind;
        o.path = FinalPath(*doc.stream, full);
        size = doc.stream->Size();
        Guarded(doc, Status::Unreadable, L"reading the tags", [&] {
            o.model = ReadModel(doc, true);
            o.audio = AudioOf(doc);
        });
        KeepKnownPictures(req, o.model);
        DropUnstorable(o.kind, o.model, req);
        const bool unordered = o.kind == Kind::Asf;
        if (SameModel(req.fields, req.pictures, o.model, unordered)) {
            result.rejected = RejectedBy(o.kind, req, o.model);
            return;
        }
        // Dry run in memory: a request the format would store as it already is changes nothing on disk.
        Model trial;
        Guarded(doc, Status::Failed, L"checking the tags", [&] {
            Apply(doc, req, o.model, false);
            trial = ReadModel(doc, true);
        });
        if (SameModel(o.model, trial, unordered)) {
            result.rejected = RejectedBy(o.kind, req, trial);
            return;
        }
        o.digest = PayloadDigest(o.kind, *doc.stream);
    }

    const DWORD attributes = GetFileAttributesW(o.path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY) != 0) {
        Throw(Status::ReadOnly, L"the file has the read-only attribute");
    }

    if (size > static_cast<std::int64_t>(kInPlaceBytes)) {
        result.rejected = EditInPlace(o, req).rejected;
        return;
    }

    Edited edited = EditCopy(o, req, false);
    if (edited.versionThree && edited.checked.rejected.size() > req.rejected.size()) {
        Edited retry = EditCopy(o, req, true);
        if (retry.checked.rejected.size() < edited.checked.rejected.size()) {
            edited = std::move(retry);
        }
    }
    result.rejected = edited.checked.rejected;
    if (edited.checked.unchanged) {
        return;
    }
    ReplaceOriginal(o.path, edited.file.Path());
    edited.file.Remove();
}

} // namespace

Status Read(const std::filesystem::path& path, Info& info, const ReadOptions& options, std::wstring* detail) {
    info = Info{};
    const Outcome outcome = Run([&] { ReadImpl(path, info, options, false); });
    if (outcome.status != Status::Ok) {
        info = Info{};
    }
    if (detail != nullptr) {
        *detail = outcome.detail;
    }
    return outcome.status;
}

Status ReadPicture(const std::filesystem::path& path, Picture& picture) {
    picture = Picture{};
    Info info;
    const Outcome outcome = Run([&] { ReadImpl(path, info, ReadOptions{true, false}, true); });
    if (outcome.status == Status::Ok && !info.pictures.empty()) {
        picture = std::move(info.pictures.front());
    }
    return outcome.status;
}

WriteResult Write(const std::filesystem::path& path, const Info& info) {
    WriteResult result;
    const Outcome outcome = Run([&] { WriteImpl(path, info, result); });
    result.status = outcome.status;
    result.detail = outcome.detail;
    if (outcome.status != Status::Ok) {
        result.rejected.clear();
    }
    return result;
}

} // namespace maximus_studio::tags
