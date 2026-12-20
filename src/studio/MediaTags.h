#pragma once
// Tags, cover art and audio properties of a media file, read and written with TagLib (MPL; THIRD-PARTY-NOTICES.txt):
// ID3v1/ID3v2 (MP3, AAC, WAV, AIFF), Vorbis comments (FLAC, Ogg Vorbis, Opus, Speex), APEv2 (Monkey's Audio, WavPack,
// Musepack, TrueAudio), MP4 atoms (M4A, M4B, MP4), ASF/WMA, RIFF INFO, Matroska/WebM tags and the like. One list of named
// fields serves every format, so that the editor never depends on the container: a standard field is stored by each
// format the way that format's players expect it (TIT2, ©nam, TITLE, WM/Title...), a custom field the way the format
// keeps free-form data (TXXX frame, "----" atom, Vorbis or APE item, ASF descriptor). What the editor does not show
// (ID3 frames such as PRIV, UFID, GEOB, CHAP, unknown atoms...) is left untouched by Write.
// No state: every function takes a path. Safe to call from any thread, one call per file at a time.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::tags {

inline constexpr size_t kMaxFields = 512;               // fields of a file the editor accepts
inline constexpr size_t kMaxValues = 64;                // values of one field
inline constexpr size_t kMaxValueChars = 1u << 20;      // characters of one value (lyrics included)
inline constexpr size_t kMaxPictures = 16;
inline constexpr size_t kMaxPictureBytes = 16u << 20;   // one picture
inline constexpr std::uintmax_t kInPlaceBytes = 1ull << 30; // above this size Write edits the file itself, not a copy

struct Field {
    std::wstring name;                // upper case: TITLE, ARTIST... (StandardFields), or the name of a custom field
    std::vector<std::wstring> values; // several values for artists, genres...; never empty, no empty value
};

struct Picture {
    std::wstring type = L"Front Cover"; // TagLib's names of the ID3 picture types: "Front Cover", "Back Cover", "Artist"...
    std::wstring mime;                  // image/jpeg, image/png, image/gif, image/bmp, image/webp; ImageMimeType fills it
    std::wstring description;
    std::vector<std::uint8_t> data;
};

struct AudioProperties {
    int lengthMs = 0;
    int bitrate = 0;       // kbit/s
    int sampleRate = 0;    // Hz
    int channels = 0;
    int bitsPerSample = 0; // 0 when the codec has no such notion
};

struct Info {
    std::wstring format; // "MP3", "FLAC", "Ogg Vorbis", "Opus", "MP4", "WMA", "WAV", "AIFF", "APE", "WavPack", "Matroska"...
    AudioProperties audio;
    std::vector<Field> fields;     // standard fields in StandardFields() order, then the custom ones alphabetically
    std::vector<Picture> pictures; // cover art, front cover first
    bool readOnly = false;         // the file has the read-only attribute: Write fails until it is cleared
};

struct ReadOptions {
    bool pictures = true; // false: no picture is loaded (lists of files)
    bool audio = true;
};

enum class Status {
    Ok,
    NotFound,    // no such file
    Unsupported, // a format TagLib does not know, or one that cannot hold tags
    Unreadable,  // the file cannot be opened for reading or is damaged
    ReadOnly,    // read-only attribute, or a medium that refuses writing
    InUse,       // another program (the player included) holds the file open
    TooLarge,    // more fields, values, pictures or bytes than the limits above
    Failed,      // writing failed; the original file is intact
};

struct WriteResult {
    Status status = Status::Ok;
    std::vector<std::wstring> rejected; // fields that this format cannot hold (the others were saved)
    std::wstring detail;                // technical detail for the log, English
};

// Fields of the editor in display order: TITLE SUBTITLE ARTIST ALBUM ALBUMARTIST TRACKNUMBER DISCNUMBER DATE GENRE
// COMMENT COMPOSER LYRICIST CONDUCTOR PERFORMER LYRICS BPM COPYRIGHT LABEL ISRC GROUPING COMPILATION LANGUAGE MOOD...
// (the exact list is the one TagLib maps to every format). Any other name is a custom field.
const std::vector<std::wstring>& StandardFields();
bool IsStandardField(std::wstring_view name);
// Name as every format can store it: trimmed, upper case, 1 to 64 characters of printable ASCII without '=' and '~';
// empty if the name is not valid.
std::wstring NormalizeFieldName(std::wstring_view name);

// By extension only (mp3 flac ogg oga opus spx m4a m4b m4v mp4 wma wmv asf wav aif aiff aifc ape wv mpc tta dsf dff mka
// mkv webm ...): whether Read is worth trying.
bool Supports(const std::filesystem::path& path);
// "image/jpeg", "image/png", "image/gif", "image/bmp" or "image/webp" from the first bytes; empty if unknown.
std::wstring ImageMimeType(const std::vector<std::uint8_t>& data);

Status Read(const std::filesystem::path& path, Info& info, const ReadOptions& options = {}, std::wstring* detail = nullptr);
// The front cover, else the first picture: the quick path of the player.
Status ReadPicture(const std::filesystem::path& path, Picture& picture);

// Replaces the tag content (fields and pictures) of the file with `info`; names are normalized, empty values and
// duplicate names merged, `mime` and `format` ignored (the type of each picture comes from its bytes: JPEG, PNG, GIF,
// BMP or WebP, else TooLarge/Unsupported). Does nothing, and does not touch the file, when the content is unchanged.
// The file is replaced atomically (copy, edit, check, ReplaceFile) unless it exceeds kInPlaceBytes: a failure, a power cut or a
// refusal never leaves a damaged file.
WriteResult Write(const std::filesystem::path& path, const Info& info);

} // namespace maximus_studio::tags
