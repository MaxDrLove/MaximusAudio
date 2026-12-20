// Offline test of the tag engine (MediaTags): files of every format generated here, edited and checked by an independent
// parser, the safe write against sharing, read-only and hostile files, Windows' own parsers as a second opinion.
// `TagsTest.exe --real [folder...]` reads the media found on this machine instead (smoke test, nothing is modified).
#include "MediaTags.h"

#include <windows.h>

#include <aclapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propkey.h>
#include <propsys.h>
#include <propvarutil.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace tags = maximus_studio::tags;

namespace {

using Bytes = std::vector<std::uint8_t>;
using Path = std::filesystem::path;
using Clock = std::chrono::steady_clock;

const Clock::time_point g_started = Clock::now();
std::atomic<int> g_failures{0};
std::atomic<int> g_checks{0};
std::atomic<int> g_skips{0};
std::mutex g_print;

void Say(FILE* out, const char* prefix, const std::string& text) {
    std::lock_guard<std::mutex> lock(g_print);
    std::fprintf(out, "%s%s\n", prefix, text.c_str());
    std::fflush(out);
}

void Check(bool ok, const std::string& what) {
    ++g_checks;
    if (ok) return;
    ++g_failures;
    Say(stderr, "FAIL: ", what);
}

void Note(const std::string& text) { Say(stdout, "note: ", text); }

void Skip(const std::string& text) {
    ++g_skips;
    Say(stdout, "skipped: ", text);
}

std::string Utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(std::max(n, 0)), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring FromUtf8(std::string_view text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

const char* StatusName(tags::Status status) {
    switch (status) {
    case tags::Status::Ok: return "Ok";
    case tags::Status::NotFound: return "NotFound";
    case tags::Status::Unsupported: return "Unsupported";
    case tags::Status::Unreadable: return "Unreadable";
    case tags::Status::ReadOnly: return "ReadOnly";
    case tags::Status::InUse: return "InUse";
    case tags::Status::TooLarge: return "TooLarge";
    case tags::Status::Failed: return "Failed";
    }
    return "?";
}

std::string Describe(const tags::WriteResult& result) {
    std::string text = StatusName(result.status);
    if (!result.rejected.empty()) {
        text += " rejected:";
        for (const auto& name : result.rejected) text += " [" + Utf8(name) + "]";
    }
    if (!result.detail.empty()) text += " (" + Utf8(result.detail) + ")";
    return text;
}

// Bytes -----------------------------------------------------------------------------------------------------------

class W {
public:
    Bytes b;
    W& S(std::string_view s) {
        b.insert(b.end(), s.begin(), s.end());
        return *this;
    }
    W& Add(const Bytes& v) {
        b.insert(b.end(), v.begin(), v.end());
        return *this;
    }
    W& U8(unsigned v) {
        b.push_back(static_cast<std::uint8_t>(v));
        return *this;
    }
    W& B16(unsigned v) { return U8(v >> 8).U8(v); }
    W& B24(unsigned v) { return U8(v >> 16).U8(v >> 8).U8(v); }
    W& B32(std::uint32_t v) { return B16(v >> 16).B16(v & 0xFFFF); }
    W& B64(std::uint64_t v) { return B32(static_cast<std::uint32_t>(v >> 32)).B32(static_cast<std::uint32_t>(v)); }
    W& L16(unsigned v) { return U8(v).U8(v >> 8); }
    W& L32(std::uint32_t v) { return L16(v & 0xFFFF).L16(v >> 16); }
    W& L64(std::uint64_t v) { return L32(static_cast<std::uint32_t>(v)).L32(static_cast<std::uint32_t>(v >> 32)); }
    W& Sync32(std::uint32_t v) { return U8((v >> 21) & 0x7F).U8((v >> 14) & 0x7F).U8((v >> 7) & 0x7F).U8(v & 0x7F); }
    W& Zero(size_t n) {
        b.insert(b.end(), n, 0);
        return *this;
    }
    size_t Size() const { return b.size(); }
};

std::uint32_t Be32At(const Bytes& b, size_t at) {
    return (static_cast<std::uint32_t>(b[at]) << 24) | (static_cast<std::uint32_t>(b[at + 1]) << 16) |
           (static_cast<std::uint32_t>(b[at + 2]) << 8) | b[at + 3];
}
std::uint32_t Le32At(const Bytes& b, size_t at) {
    return (static_cast<std::uint32_t>(b[at + 3]) << 24) | (static_cast<std::uint32_t>(b[at + 2]) << 16) |
           (static_cast<std::uint32_t>(b[at + 1]) << 8) | b[at];
}
std::uint64_t Be64At(const Bytes& b, size_t at) { return (static_cast<std::uint64_t>(Be32At(b, at)) << 32) | Be32At(b, at + 4); }
std::uint64_t Le64At(const Bytes& b, size_t at) { return (static_cast<std::uint64_t>(Le32At(b, at + 4)) << 32) | Le32At(b, at); }
unsigned Be16At(const Bytes& b, size_t at) { return (static_cast<unsigned>(b[at]) << 8) | b[at + 1]; }
unsigned Le16At(const Bytes& b, size_t at) { return (static_cast<unsigned>(b[at + 1]) << 8) | b[at]; }

bool HasAt(const Bytes& b, size_t at, std::string_view tag) {
    return at <= b.size() && tag.size() <= b.size() - at && std::memcmp(b.data() + at, tag.data(), tag.size()) == 0;
}

// Deterministic noise; no 0xFF byte unless asked, so that it never looks like an MPEG sync word.
Bytes Noise(size_t n, std::uint32_t seed, bool avoidFF = true) {
    Bytes b(n);
    std::uint32_t x = (seed * 2654435761u + 0x9E3779B9u) | 1u;
    for (auto& v : b) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        v = static_cast<std::uint8_t>(avoidFF ? (x >> 8) % 255 : (x >> 8));
    }
    return b;
}

std::uint64_t Fnv(const Bytes& b) {
    std::uint64_t h = 1469598103934665603ull;
    for (const auto v : b) h = (h ^ v) * 1099511628211ull;
    return h;
}

size_t Find(const Bytes& hay, const Bytes& needle, size_t from = 0) {
    if (needle.empty() || hay.size() < needle.size() || from > hay.size() - needle.size()) return std::string::npos;
    const auto it = std::search(hay.begin() + static_cast<std::ptrdiff_t>(from), hay.end(), std::boyer_moore_searcher(needle.begin(), needle.end()));
    return it == hay.end() ? std::string::npos : static_cast<size_t>(it - hay.begin());
}

std::uint32_t OggCrc(const std::uint8_t* p, size_t n) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t r = i << 24;
            for (int k = 0; k < 8; ++k) r = (r & 0x80000000u) ? (r << 1) ^ 0x04C11DB7u : (r << 1);
            t[i] = r;
        }
        return t;
    }();
    std::uint32_t crc = 0;
    for (size_t i = 0; i < n; ++i) crc = (crc << 8) ^ table[((crc >> 24) & 0xFF) ^ p[i]];
    return crc;
}

std::uint32_t Crc32(const std::uint8_t* p, size_t n) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t r = i;
            for (int k = 0; k < 8; ++k) r = (r & 1) ? (r >> 1) ^ 0xEDB88320u : (r >> 1);
            t[i] = r;
        }
        return t;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) crc = (crc >> 8) ^ table[(crc ^ p[i]) & 0xFF];
    return ~crc;
}

// Pictures ----------------------------------------------------------------------------------------------------------

Bytes JpegImage(size_t total, std::uint32_t seed) {
    W w;
    w.U8(0xFF).U8(0xD8).U8(0xFF).U8(0xE0).B16(16).S("JFIF").U8(0).U8(1).U8(1).U8(0).B16(1).B16(1).U8(0).U8(0);
    w.U8(0xFF).U8(0xC0).B16(11).U8(8).B16(16).B16(16).U8(1).U8(1).U8(0x11).U8(0);
    std::uint32_t part = 0;
    while (w.Size() + 2 < total) {
        const size_t room = std::min<size_t>(total - w.Size() - 2, 60000);
        if (room < 5) break;
        w.U8(0xFF).U8(0xFE).B16(static_cast<unsigned>(room - 2));
        w.Add(Noise(room - 4, seed + part++));
    }
    while (w.Size() + 2 < total) w.U8(0);
    w.U8(0xFF).U8(0xD9);
    return w.b;
}

Bytes PngImage(size_t total, std::uint32_t seed) {
    const auto chunk = [](W& w, std::string_view type, const Bytes& data) {
        Bytes crcInput(type.begin(), type.end());
        crcInput.insert(crcInput.end(), data.begin(), data.end());
        w.B32(static_cast<std::uint32_t>(data.size())).S(type).Add(data).B32(Crc32(crcInput.data(), crcInput.size()));
    };
    W w;
    w.U8(0x89).S("PNG\r\n\x1a\n");
    chunk(w, "IHDR", W().B32(8).B32(8).U8(8).U8(2).U8(0).U8(0).U8(0).b);
    size_t part = 0;
    while (w.Size() + 12 + 12 < total) {
        const size_t body = std::min<size_t>(total - w.Size() - 24, 1u << 20);
        chunk(w, "IDAT", Noise(body, seed + static_cast<std::uint32_t>(part++)));
    }
    chunk(w, "IEND", {});
    return w.b;
}

Bytes GifImage(std::uint32_t seed) {
    W w;
    w.S("GIF89a").L16(4).L16(4).U8(0x80).U8(0).U8(0).Add(Noise(6, seed)).U8(0x3B);
    return w.b;
}

Bytes BmpImage(std::uint32_t seed) {
    W w;
    w.S("BM").L32(70).L16(0).L16(0).L32(54).L32(40).L32(2).L32(2).L16(1).L16(24).L32(0).L32(16).L32(2835).L32(2835).L32(0).L32(0);
    w.Add(Noise(16, seed));
    return w.b;
}

Bytes WebpImage(std::uint32_t seed) {
    W w;
    w.S("RIFF").L32(4 + 8 + 10 + 4).S("WEBP").S("VP8 ").L32(14).U8(0x30).U8(0x01).U8(0x00).U8(0x9D).U8(0x01).U8(0x2A).L16(8).L16(8).Add(Noise(4, seed));
    return w.b;
}

tags::Picture MakePicture(const Bytes& data, std::wstring type = L"Front Cover", std::wstring description = L"") {
    tags::Picture p;
    p.type = std::move(type);
    p.description = std::move(description);
    p.data = data;
    return p;
}

// Files and folders ---------------------------------------------------------------------------------------------------

std::wstring Extended(const Path& path) {
    std::wstring text = path.wstring();
    if (text.rfind(L"\\\\?\\", 0) == 0 || !path.is_absolute()) return text;
    return text.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC\\" + text.substr(2) : L"\\\\?\\" + text;
}

std::wstring Long(const Path& path) {
    std::wstring text = path.wstring();
    if (text.size() >= 240 && text.rfind(L"\\\\?\\", 0) != 0 && path.is_absolute()) {
        text = text.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC\\" + text.substr(2) : L"\\\\?\\" + text;
    }
    return text;
}

bool WriteAll(const Path& path, const Bytes& bytes) {
    HANDLE h = CreateFileW(Long(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t done = 0;
    bool ok = true;
    while (done < bytes.size() && ok) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - done, 1u << 24));
        DWORD written = 0;
        ok = WriteFile(h, bytes.data() + done, chunk, &written, nullptr) && written == chunk;
        done += written;
    }
    return CloseHandle(h) && ok;
}

bool ReadAll(const Path& path, Bytes& out) {
    out.clear();
    HANDLE h = CreateFileW(Long(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) != FALSE;
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        size_t done = 0;
        while (done < out.size() && ok) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - done, 1u << 24));
            DWORD got = 0;
            ok = ReadFile(h, out.data() + done, chunk, &got, nullptr) && got != 0;
            done += got;
        }
    }
    CloseHandle(h);
    if (!ok) out.clear();
    return ok;
}

Bytes Slurp(const Path& path) {
    Bytes b;
    ReadAll(path, b);
    return b;
}

struct Times {
    FILETIME created{};
    FILETIME written{};
};

bool GetTimes(const Path& path, Times& t) {
    HANDLE h = CreateFileW(Long(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = GetFileTime(h, &t.created, nullptr, &t.written) != FALSE;
    CloseHandle(h);
    return ok;
}

bool SetTimes(const Path& path, const Times& t) {
    HANDLE h = CreateFileW(Long(path).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = SetFileTime(h, &t.created, nullptr, &t.written) != FALSE;
    CloseHandle(h);
    return ok;
}

bool SameTimes(const Times& a, const Times& b) {
    return a.created.dwLowDateTime == b.created.dwLowDateTime && a.created.dwHighDateTime == b.created.dwHighDateTime &&
           a.written.dwLowDateTime == b.written.dwLowDateTime && a.written.dwHighDateTime == b.written.dwHighDateTime;
}

DWORD Attributes(const Path& path) { return GetFileAttributesW(Long(path).c_str()); }

std::vector<std::wstring> NamesIn(const Path& dir) {
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW data;
    HANDLE h = FindFirstFileW((Long(dir) + L"\\*").c_str(), &data);
    if (h == INVALID_HANDLE_VALUE) return names;
    do {
        const std::wstring name = data.cFileName;
        if (name != L"." && name != L"..") names.push_back(name);
    } while (FindNextFileW(h, &data));
    FindClose(h);
    std::sort(names.begin(), names.end());
    return names;
}

// Temporary files of the engine (".mx-*.tmp", ".mx-*.bak") that a call left in `dir`.
std::vector<std::wstring> Leftovers(const Path& dir) {
    std::vector<std::wstring> names = NamesIn(dir);
    names.erase(std::remove_if(names.begin(), names.end(), [](const std::wstring& n) { return n.rfind(L".mx-", 0) != 0; }), names.end());
    return names;
}

void ClearAttributes(const Path& root) {
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(Extended(root), std::filesystem::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        SetFileAttributesW(Extended(it->path()).c_str(), FILE_ATTRIBUTE_NORMAL);
    }
}

void Wipe(const Path& root) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        std::error_code ec;
        std::filesystem::remove_all(Extended(root), ec);
        if (!std::filesystem::exists(Extended(root), ec)) return;
        ClearAttributes(root);
        Sleep(50);
    }
}

class Sandbox {
public:
    Sandbox() {
        wchar_t temp[MAX_PATH + 2];
        const DWORD n = GetTempPathW(MAX_PATH, temp);
        const Path base = n != 0 ? Path(std::wstring(temp, n)) : std::filesystem::temp_directory_path();
        PurgeStale(base);
        root_ = base / (L"maximus-tags-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        std::error_code ec;
        std::filesystem::create_directories(root_, ec);
    }
    ~Sandbox() { Wipe(root_); }
    Sandbox(const Sandbox&) = delete;
    Sandbox& operator=(const Sandbox&) = delete;
    const Path& Root() const { return root_; }
    Path Folder(const std::wstring& name) const {
        const Path path = root_ / name;
        std::error_code ec;
        std::filesystem::create_directories(Long(path), ec);
        return path;
    }

private:
    // A run that was killed leaves its folder behind; remove the old ones.
    static void PurgeStale(const Path& base) {
        std::error_code ec;
        const auto now = std::filesystem::file_time_type::clock::now();
        for (std::filesystem::directory_iterator it(base, std::filesystem::directory_options::skip_permission_denied, ec), end; !ec && it != end;
             it.increment(ec)) {
            const std::wstring name = it->path().filename().wstring();
            if (name.rfind(L"maximus-tags-test-", 0) != 0) continue;
            std::error_code stamp;
            const auto written = std::filesystem::last_write_time(it->path(), stamp);
            if (!stamp && now - written > std::chrono::hours(2)) Wipe(it->path());
        }
    }
    Path root_;
};

// Generated media -------------------------------------------------------------------------------------------------------

struct Caps {
    size_t maxPictures = tags::kMaxPictures; // pictures the format keeps
    bool pictureMeta = true;                 // type and description of a picture survive
    bool webp = true;
    bool colon = true;                       // a custom field name may contain ':'
    bool multiValue = true;
    bool joinsSingle = false;                // TITLE, ARTIST, COMMENT and COPYRIGHT keep one string: several values are joined
    bool unordered = false;                  // the order of several values (and of the pictures after the front cover) is not kept
    bool numeric = false;                    // TRACKNUMBER, DISCNUMBER and BPM live in numeric atoms (MP4)
};

struct Sample {
    std::string name;
    std::wstring ext;
    Bytes bytes;
    std::wstring format;
    int sampleRate = 44100;
    int channels = 2;
    Caps caps;
    // Independent check of the file structure and of the audio data: empty when the file is sound.
    std::function<std::string(const Bytes&)> verify;
};

Bytes Cat(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

Bytes Str(std::string_view s) { return Bytes(s.begin(), s.end()); }

// MP3 and ID3 ---------------------------------------------------------------------------------------------------------

constexpr size_t kMp3FrameBytes = 417;

Bytes Mp3Frames(int frames, std::uint32_t seed) {
    Bytes out;
    for (int i = 0; i < frames; ++i) {
        out.insert(out.end(), {0xFF, 0xFB, 0x90, 0x00});
        const Bytes n = Noise(kMp3FrameBytes - 4, seed + static_cast<std::uint32_t>(i));
        out.insert(out.end(), n.begin(), n.end());
    }
    return out;
}

Bytes Id3Frame(int major, std::string_view id, const Bytes& payload) {
    W w;
    w.S(id);
    if (major == 2) {
        w.B24(static_cast<unsigned>(payload.size()));
    } else {
        if (major == 4) {
            w.Sync32(static_cast<std::uint32_t>(payload.size()));
        } else {
            w.B32(static_cast<std::uint32_t>(payload.size()));
        }
        w.B16(0);
    }
    return w.Add(payload).b;
}

Bytes Id3Tag(int major, const std::vector<Bytes>& frames, size_t padding) {
    size_t body = padding;
    for (const auto& f : frames) body += f.size();
    W w;
    w.S("ID3").U8(static_cast<unsigned>(major)).U8(0).U8(0).Sync32(static_cast<std::uint32_t>(body));
    for (const auto& f : frames) w.Add(f);
    return w.Zero(padding).b;
}

Bytes Latin1Text(std::string_view text) { return W().U8(0).S(text).b; }

Bytes Id3v1Tag() {
    W w;
    w.S("TAG");
    const auto field = [&](std::string_view s, size_t n) {
        w.S(s);
        w.Zero(n - s.size());
    };
    field("Old Title", 30);
    field("Old Artist", 30);
    field("Old Album", 30);
    field("1999", 4);
    field("Old comment", 28);
    w.U8(0).U8(7).U8(17);
    return w.b;
}

Bytes ApeTagBytes(const std::vector<std::pair<std::string, std::string>>& items) {
    W body;
    for (const auto& [key, value] : items) body.L32(static_cast<std::uint32_t>(value.size())).L32(0).S(key).U8(0).S(value);
    const std::uint32_t size = static_cast<std::uint32_t>(body.Size() + 32);
    const auto edge = [&](std::uint32_t flags) {
        return W().S("APETAGEX").L32(2000).L32(size).L32(static_cast<std::uint32_t>(items.size())).L32(flags).Zero(8).b;
    };
    return Cat({edge(0xA0000000u), body.b, edge(0x80000000u)});
}

struct Id3Item {
    std::string id;
    Bytes payload;
    size_t offset = 0;
};

// Frames of the ID3v2 tag at the start of the file (v2.2, v2.3 or v2.4); `size` is the whole tag with its padding.
bool ParseId3(const Bytes& b, int& major, size_t& size, std::vector<Id3Item>& frames, std::string& error) {
    frames.clear();
    if (b.size() < 10 || !HasAt(b, 0, "ID3")) {
        error = "no ID3v2 tag";
        return false;
    }
    major = b[3];
    const size_t tag = (static_cast<size_t>(b[6]) << 21) | (static_cast<size_t>(b[7]) << 14) | (static_cast<size_t>(b[8]) << 7) | b[9];
    size = 10 + tag;
    if (size > b.size() || (b[5] & 0x40) != 0) {
        error = "bad ID3v2 size or extended header";
        return false;
    }
    const size_t idLen = major == 2 ? 3 : 4;
    const size_t headLen = major == 2 ? 6 : 10;
    size_t at = 10;
    while (at + headLen <= size) {
        if (b[at] == 0) break;
        Id3Item item;
        item.id.assign(reinterpret_cast<const char*>(b.data() + at), idLen);
        size_t n = 0;
        if (major == 2) {
            n = (static_cast<size_t>(b[at + 3]) << 16) | (static_cast<size_t>(b[at + 4]) << 8) | b[at + 5];
        } else if (major == 4) {
            n = (static_cast<size_t>(b[at + 4]) << 21) | (static_cast<size_t>(b[at + 5]) << 14) | (static_cast<size_t>(b[at + 6]) << 7) | b[at + 7];
        } else {
            n = Be32At(b, at + 4);
        }
        if (at + headLen + n > size) {
            error = "ID3v2 frame " + item.id + " overruns the tag";
            return false;
        }
        item.offset = at;
        item.payload.assign(b.begin() + static_cast<std::ptrdiff_t>(at + headLen), b.begin() + static_cast<std::ptrdiff_t>(at + headLen + n));
        frames.push_back(std::move(item));
        at += headLen + n;
    }
    for (size_t i = at; i < size; ++i) {
        if (b[i] != 0) {
            error = "garbage in the ID3v2 padding";
            return false;
        }
    }
    return true;
}

const Id3Item* FindFrame(const std::vector<Id3Item>& frames, std::string_view id) {
    for (const auto& f : frames) {
        if (f.id == id) return &f;
    }
    return nullptr;
}

// Frames that the editor never shows: Write has to leave them alone.
std::vector<Bytes> ForeignFrames(int major) {
    const std::string owner = "owner@example.com";
    std::vector<Bytes> frames;
    frames.push_back(Id3Frame(major, "PRIV", Cat({Str(owner), {0}, Noise(40, 11)})));
    frames.push_back(Id3Frame(major, "UFID", Cat({Str("http://example.com/id"), {0}, Noise(24, 12)})));
    frames.push_back(Id3Frame(major, "GEOB", Cat({{0}, Str("application/octet-stream"), {0}, Str("file.bin"), {0}, Str("blob"), {0}, Noise(64, 13)})));
    frames.push_back(Id3Frame(major, "POPM", Cat({Str("user@example.com"), {0, 196}, W().B32(5).b})));
    frames.push_back(Id3Frame(major, "CHAP", Cat({Str("chp1"), {0}, W().B32(0).B32(1000).B32(0xFFFFFFFFu).B32(0xFFFFFFFFu).b,
                                                  Id3Frame(major, "TIT2", Latin1Text("Chapter one"))})));
    return frames;
}

Bytes ApicFrame(int major, const Bytes& image, std::string_view mime, unsigned type) {
    return Id3Frame(major, "APIC", Cat({{0}, Str(mime), {0}, {static_cast<std::uint8_t>(type)}, Str("cover"), {0}, image}));
}

std::string Mp3Verify(const Bytes& b, const Bytes& frames, bool expectTag) {
    size_t at = 0;
    if (HasAt(b, 0, "ID3")) {
        int major = 0;
        size_t size = 0;
        std::vector<Id3Item> items;
        std::string error;
        if (!ParseId3(b, major, size, items, error)) return error;
        if (major < 2 || major > 4) return "ID3v2 major version " + std::to_string(major);
        at = size;
    } else if (expectTag) {
        return "the ID3v2 tag is missing";
    }
    if (b.size() < at + frames.size() || std::memcmp(b.data() + at, frames.data(), frames.size()) != 0) return "the MPEG frames moved or changed";
    const size_t tail = b.size() - at - frames.size();
    if (tail != 0 && !(tail == 128 && HasAt(b, at + frames.size(), "TAG")) && !HasAt(b, at + frames.size(), "APETAGEX") &&
        !HasAt(b, b.size() - 32, "APETAGEX") && !(tail > 128 && HasAt(b, b.size() - 128, "TAG"))) {
        return "unexpected bytes after the MPEG frames";
    }
    return {};
}

enum class Mp3Kind { None, V22, V23, V24, V1, Ape };

Sample MakeMp3(Mp3Kind kind) {
    static const char* const names[] = {"mp3-none", "mp3-v22", "mp3-v23", "mp3-v24", "mp3-v1", "mp3-ape"};
    Sample s;
    s.name = names[static_cast<int>(kind)];
    s.ext = L"mp3";
    s.format = L"MP3";
    const Bytes frames = Mp3Frames(60, 100);
    const Bytes jpeg = JpegImage(900, 5);
    Bytes tag;
    Bytes tail;
    if (kind == Mp3Kind::V22) {
        tag = Id3Tag(2, {Id3Frame(2, "TT2", Latin1Text("Old Title")), Id3Frame(2, "TP1", Latin1Text("Old Artist")),
                         Id3Frame(2, "TAL", Latin1Text("Old Album")), Id3Frame(2, "TRK", Latin1Text("2/9")),
                         Id3Frame(2, "PIC", Cat({{0}, Str("JPG"), {3}, Str("front"), {0}, jpeg}))}, 64);
    } else if (kind == Mp3Kind::V23 || kind == Mp3Kind::V24) {
        const int major = kind == Mp3Kind::V23 ? 3 : 4;
        std::vector<Bytes> items = {Id3Frame(major, "TIT2", Latin1Text("Old Title")), Id3Frame(major, "TPE1", Latin1Text("Old Artist")),
                                    Id3Frame(major, "TALB", Latin1Text("Old Album")), Id3Frame(major, "TRCK", Latin1Text("2/9")),
                                    Id3Frame(major, major == 3 ? "TYER" : "TDRC", Latin1Text("1999")),
                                    Id3Frame(major, "COMM", Cat({{0}, Str("eng"), {0}, Str("Old comment")})),
                                    ApicFrame(major, jpeg, "image/jpeg", 3)};
        for (auto& f : ForeignFrames(major)) items.push_back(std::move(f));
        tag = Id3Tag(major, items, 300);
    } else if (kind == Mp3Kind::V1) {
        tail = Id3v1Tag();
    } else if (kind == Mp3Kind::Ape) {
        tail = ApeTagBytes({{"Title", "Ape Title"}, {"Artist", "Ape Artist"}, {"Album", "Ape Album"}});
    }
    s.bytes = Cat({tag, frames, tail});
    s.caps.colon = true;
    if (kind == Mp3Kind::Ape) {
        s.caps.maxPictures = 2;
        s.caps.pictureMeta = false;
    }
    s.verify = [frames](const Bytes& b) { return Mp3Verify(b, frames, false); };
    return s;
}

// FLAC ---------------------------------------------------------------------------------------------------------------

Bytes FlacBlock(unsigned type, bool last, const Bytes& data) {
    return W().U8((last ? 0x80u : 0u) | type).B24(static_cast<unsigned>(data.size())).Add(data).b;
}

Bytes VorbisCommentBody(std::string_view vendor, const std::vector<std::string>& comments) {
    W w;
    w.L32(static_cast<std::uint32_t>(vendor.size())).S(vendor).L32(static_cast<std::uint32_t>(comments.size()));
    for (const auto& c : comments) w.L32(static_cast<std::uint32_t>(c.size())).S(c);
    return w.b;
}

Bytes FlacStreamInfo() {
    const std::uint64_t packed = (44100ull << 44) | (1ull << 41) | (15ull << 36) | 88200ull;
    return W().B16(4096).B16(4096).B24(0).B24(0).B64(packed).Zero(16).b;
}

Bytes FlacPicture(const Bytes& image, std::string_view mime, unsigned type) {
    return W().B32(type).B32(static_cast<std::uint32_t>(mime.size())).S(mime).B32(5).S("cover").B32(16).B32(16).B32(24).B32(0)
        .B32(static_cast<std::uint32_t>(image.size())).Add(image).b;
}

struct FlacLayout {
    struct Block {
        unsigned type;
        size_t offset;
        size_t size;
        bool last;
    };
    std::vector<Block> blocks;
    size_t audio = 0;
};

bool ParseFlac(const Bytes& b, FlacLayout& layout, std::string& error) {
    if (!HasAt(b, 0, "fLaC")) {
        error = "no fLaC marker";
        return false;
    }
    size_t at = 4;
    for (;;) {
        if (at + 4 > b.size()) {
            error = "metadata blocks overrun the file";
            return false;
        }
        const bool last = (b[at] & 0x80) != 0;
        const size_t n = (static_cast<size_t>(b[at + 1]) << 16) | (static_cast<size_t>(b[at + 2]) << 8) | b[at + 3];
        if (at + 4 + n > b.size()) {
            error = "a metadata block overruns the file";
            return false;
        }
        layout.blocks.push_back({b[at] & 0x7Fu, at, 4 + n, last});
        at += 4 + n;
        if (last) break;
    }
    layout.audio = at;
    return true;
}

Bytes FlacAudio(int frames, std::uint32_t seed) {
    Bytes out;
    for (int i = 0; i < frames; ++i) {
        out.insert(out.end(), {0xFF, 0xF8});
        const Bytes n = Noise(300 + static_cast<size_t>(i % 7) * 11, seed + static_cast<std::uint32_t>(i));
        out.insert(out.end(), n.begin(), n.end());
    }
    return out;
}

enum class FlacKind { Plain, NoPadding, Rich };

Sample MakeFlac(FlacKind kind) {
    static const char* const names[] = {"flac-plain", "flac-nopadding", "flac-rich"};
    Sample s;
    s.name = names[static_cast<int>(kind)];
    s.ext = L"flac";
    s.format = L"FLAC";
    const Bytes audio = FlacAudio(40, 200);
    const Bytes streamInfo = FlacStreamInfo();
    const Bytes application = Cat({Str("abcd"), Noise(30, 21)});
    const Bytes seek = W().B64(0).B64(0).B16(4096).b;
    Bytes head = Str("fLaC");
    const bool rich = kind == FlacKind::Rich;
    const bool padded = kind != FlacKind::NoPadding;
    head = Cat({head, FlacBlock(0, !rich && !padded, streamInfo)});
    if (rich) {
        head = Cat({head, FlacBlock(3, false, seek), FlacBlock(2, false, application),
                    FlacBlock(4, false, VorbisCommentBody("old vendor", {"TITLE=Old Title", "ARTIST=Old Artist", "REPLAYGAIN_TRACK_GAIN=-6.5 dB"})),
                    FlacBlock(6, false, FlacPicture(JpegImage(700, 8), "image/jpeg", 3))});
    }
    if (padded) head = Cat({head, FlacBlock(1, true, Bytes(rich ? 200 : 600, 0))});
    s.bytes = Cat({head, audio});
    s.verify = [audio, streamInfo, rich, application, seek](const Bytes& b) -> std::string {
        FlacLayout layout;
        std::string error;
        if (!ParseFlac(b, layout, error)) return error;
        if (b.size() - layout.audio != audio.size() || std::memcmp(b.data() + layout.audio, audio.data(), audio.size()) != 0) {
            return "the audio frames moved or changed";
        }
        if (layout.blocks.empty() || layout.blocks[0].type != 0 || layout.blocks[0].size != 4 + streamInfo.size() ||
            std::memcmp(b.data() + layout.blocks[0].offset + 4, streamInfo.data(), streamInfo.size()) != 0) {
            return "STREAMINFO changed";
        }
        for (size_t i = 1; i < layout.blocks.size(); ++i) {
            if (layout.blocks[i].last != (i + 1 == layout.blocks.size())) return "last-block flag";
        }
        if (rich) {
            const auto has = [&](unsigned type, const Bytes& data) {
                for (const auto& blk : layout.blocks) {
                    if (blk.type == type && blk.size == 4 + data.size() && std::memcmp(b.data() + blk.offset + 4, data.data(), data.size()) == 0) return true;
                }
                return false;
            };
            if (!has(2, application)) return "the APPLICATION block was lost";
            if (!has(3, seek)) return "the SEEKTABLE block was lost";
        }
        return {};
    };
    return s;
}

// Ogg -----------------------------------------------------------------------------------------------------------------

Bytes OggPage(std::uint32_t serial, std::uint32_t seq, unsigned flags, std::uint64_t granule, const std::vector<Bytes>& packets) {
    W lacing;
    W data;
    for (const auto& p : packets) {
        size_t n = p.size();
        while (n >= 255) {
            lacing.U8(255);
            n -= 255;
        }
        lacing.U8(static_cast<unsigned>(n));
        data.Add(p);
    }
    W w;
    w.S("OggS").U8(0).U8(flags).L64(granule).L32(serial).L32(seq).L32(0).U8(static_cast<unsigned>(lacing.Size())).Add(lacing.b).Add(data.b);
    const std::uint32_t crc = OggCrc(w.b.data(), w.b.size());
    w.b[22] = static_cast<std::uint8_t>(crc);
    w.b[23] = static_cast<std::uint8_t>(crc >> 8);
    w.b[24] = static_cast<std::uint8_t>(crc >> 16);
    w.b[25] = static_cast<std::uint8_t>(crc >> 24);
    return w.b;
}

struct OggInfo {
    std::vector<Bytes> packets; // every packet of the first logical stream
    size_t pages = 0;
};

bool ParseOgg(const Bytes& b, OggInfo& info, std::string& error) {
    size_t at = 0;
    std::uint32_t expect = 0;
    std::uint32_t serial = 0;
    Bytes partial;
    bool carrying = false;
    bool ended = false;
    while (at < b.size()) {
        if (at + 27 > b.size() || !HasAt(b, at, "OggS") || b[at + 4] != 0) {
            error = "bad Ogg page at " + std::to_string(at);
            return false;
        }
        const size_t segments = b[at + 26];
        if (at + 27 + segments > b.size()) {
            error = "Ogg page overruns the file";
            return false;
        }
        size_t body = 0;
        for (size_t i = 0; i < segments; ++i) body += b[at + 27 + i];
        const size_t total = 27 + segments + body;
        if (at + total > b.size()) {
            error = "Ogg page body overruns the file";
            return false;
        }
        Bytes page(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + total));
        const std::uint32_t stored = Le32At(page, 22);
        page[22] = page[23] = page[24] = page[25] = 0;
        if (OggCrc(page.data(), page.size()) != stored) {
            error = "bad Ogg CRC in page " + std::to_string(info.pages);
            return false;
        }
        const std::uint32_t pageSerial = Le32At(b, at + 14);
        const std::uint32_t seq = Le32At(b, at + 18);
        if (info.pages == 0) {
            serial = pageSerial;
            if ((b[at + 5] & 0x02) == 0) {
                error = "the first page is not marked beginning-of-stream";
                return false;
            }
        }
        if (pageSerial != serial) {
            error = "several logical streams";
            return false;
        }
        if (seq != expect++) {
            error = "page sequence numbers are not continuous at page " + std::to_string(info.pages);
            return false;
        }
        if (ended) {
            error = "page after the end of stream";
            return false;
        }
        if ((b[at + 5] & 0x04) != 0) ended = true;
        if (((b[at + 5] & 0x01) != 0) != carrying) {
            error = "continued-packet flag mismatch in page " + std::to_string(info.pages);
            return false;
        }
        size_t pos = at + 27 + segments;
        for (size_t i = 0; i < segments; ++i) {
            const size_t n = b[at + 27 + i];
            partial.insert(partial.end(), b.begin() + static_cast<std::ptrdiff_t>(pos), b.begin() + static_cast<std::ptrdiff_t>(pos + n));
            pos += n;
            if (n < 255) {
                info.packets.push_back(std::move(partial));
                partial.clear();
                carrying = false;
            } else {
                carrying = true;
            }
        }
        ++info.pages;
        at += total;
    }
    if (carrying) {
        error = "the last packet is cut";
        return false;
    }
    if (!ended) {
        error = "no end-of-stream page";
        return false;
    }
    return true;
}

Bytes OggAudioPage(std::uint32_t serial, std::uint32_t seq, int index, bool last, std::uint64_t granule, std::uint32_t seed) {
    return OggPage(serial, seq, last ? 0x04 : 0, granule,
                   {Noise(150 + static_cast<size_t>(index % 5) * 20, seed + static_cast<std::uint32_t>(index) * 2),
                    Noise(90 + static_cast<size_t>(index % 3) * 30, seed + static_cast<std::uint32_t>(index) * 2 + 1)});
}

enum class OggKind { Vorbis, Opus, Speex, Flac };

Sample MakeOgg(OggKind kind) {
    static const char* const names[] = {"ogg-vorbis", "ogg-opus", "ogg-speex", "ogg-flac"};
    Sample s;
    s.name = names[static_cast<int>(kind)];
    const std::uint32_t serial = 0x1234ABCDu;
    std::vector<Bytes> headers; // first packet, then the comment packet (and the setup packet)
    std::uint64_t granuleStep = 1024;
    switch (kind) {
    case OggKind::Vorbis:
        s.ext = L"ogg";
        s.format = L"Ogg Vorbis";
        headers.push_back(W().U8(1).S("vorbis").L32(0).U8(2).L32(44100).L32(0).L32(128000).L32(0).U8(0xB8).U8(1).b);
        headers.push_back(Cat({{3}, Str("vorbis"), VorbisCommentBody("test vendor", {"TITLE=Old Title", "ARTIST=Old Artist"}), {1}}));
        headers.push_back(Cat({{5}, Str("vorbis"), Noise(90, 3)}));
        break;
    case OggKind::Opus:
        s.ext = L"opus";
        s.format = L"Opus";
        s.sampleRate = 48000;
        granuleStep = 960;
        headers.push_back(W().S("OpusHead").U8(1).U8(2).L16(312).L32(48000).L16(0).U8(0).b);
        headers.push_back(Cat({Str("OpusTags"), VorbisCommentBody("test vendor", {"TITLE=Old Title", "ARTIST=Old Artist"})}));
        break;
    case OggKind::Speex:
        s.ext = L"spx";
        s.format = L"Speex";
        s.sampleRate = 16000;
        s.channels = 1;
        granuleStep = 320;
        headers.push_back(W().S("Speex   ").S("1.2.1").Zero(15).L32(1).L32(80).L32(16000).L32(1).L32(4).L32(1).L32(0).L32(320).L32(0).L32(1).L32(0).Zero(8).b);
        headers.push_back(VorbisCommentBody("test vendor", {"TITLE=Old Title"}));
        break;
    case OggKind::Flac:
        s.ext = L"oga";
        s.format = L"Ogg FLAC";
        headers.push_back(Cat({{0x7F}, Str("FLAC"), {1, 0}, W().B16(1).b, Str("fLaC"), FlacBlock(0, false, FlacStreamInfo())}));
        headers.push_back(FlacBlock(4, true, VorbisCommentBody("test vendor", {"TITLE=Old Title"})));
        granuleStep = 4096;
        break;
    }
    W file;
    file.Add(OggPage(serial, 0, 0x02, 0, {headers[0]}));
    std::uint32_t seq = 1;
    file.Add(OggPage(serial, seq++, 0, 0, std::vector<Bytes>(headers.begin() + 1, headers.end())));
    const size_t headerPackets = headers.size();
    std::vector<Bytes> audio;
    const int pages = 12;
    for (int i = 0; i < pages; ++i) {
        const bool last = i + 1 == pages;
        Bytes page = OggAudioPage(serial, seq++, i, last, granuleStep * static_cast<std::uint64_t>(i + 1) * 4, 300);
        file.Add(page);
    }
    s.bytes = file.b;
    OggInfo original;
    std::string error;
    if (!ParseOgg(s.bytes, original, error)) Check(false, "generator " + s.name + ": " + error);
    std::vector<Bytes> expected(original.packets.begin() + static_cast<std::ptrdiff_t>(std::min(headerPackets, original.packets.size())), original.packets.end());
    s.verify = [expected, headerPackets](const Bytes& b) -> std::string {
        OggInfo info;
        std::string problem;
        if (!ParseOgg(b, info, problem)) return problem;
        if (info.packets.size() < headerPackets) return "headers missing";
        const std::vector<Bytes> got(info.packets.begin() + static_cast<std::ptrdiff_t>(headerPackets), info.packets.end());
        if (got != expected) return "the audio packets changed";
        return {};
    };
    return s;
}

// MP4 -----------------------------------------------------------------------------------------------------------------

Bytes Box(std::string_view type, const Bytes& payload) { return W().B32(static_cast<std::uint32_t>(8 + payload.size())).S(type).Add(payload).b; }
Bytes FullBox(std::string_view type, std::uint32_t versionFlags, const Bytes& payload) { return Box(type, Cat({W().B32(versionFlags).b, payload})); }

struct Mp4Spec {
    bool moovFirst = true;
    bool co64 = false;
    int samples = 40;
    int perChunk = 1;
    bool tags = false;     // an ilst with items and atoms the editor does not know
    size_t freeInMeta = 0; // a free atom after the ilst
};

std::vector<Bytes> Mp4SampleData(int n) {
    std::vector<Bytes> out;
    for (int i = 0; i < n; ++i) out.push_back(Noise(180 + static_cast<size_t>((i * 53) % 200), 400 + static_cast<std::uint32_t>(i)));
    return out;
}

Bytes Mp4aEntry() {
    const Bytes decoderConfig = W().U8(0x40).U8(0x15).B24(0).B32(128000).B32(128000).U8(5).U8(2).U8(0x12).U8(0x10).b;
    const Bytes esDescriptor = W().U8(3).U8(25).B16(0).U8(0).U8(4).U8(17).Add(decoderConfig).U8(6).U8(1).U8(2).b;
    const Bytes esds = FullBox("esds", 0, esDescriptor);
    return Box("mp4a", Cat({Bytes(6, 0), W().B16(1).B16(0).B16(0).B32(0).B16(2).B16(16).B16(0).B16(0).B32(44100u << 16).b, esds}));
}

Bytes Mp4DataItem(std::string_view type, unsigned dataType, const Bytes& payload) {
    return Box(type, FullBox("data", dataType, Cat({W().B32(0).b, payload})));
}

Bytes Mp4Meta(const Mp4Spec& spec) {
    std::vector<Bytes> items;
    items.push_back(Mp4DataItem("\xA9nam", 1, Str("Old Title")));
    items.push_back(Mp4DataItem("\xA9" "ART", 1, Str("Old Artist")));
    items.push_back(Mp4DataItem("trkn", 0, W().B16(0).B16(2).B16(9).B16(0).b));
    items.push_back(Mp4DataItem("xyz1", 1, Str("foreign atom")));
    items.push_back(Box("----", Cat({FullBox("mean", 0, Str("com.example")), FullBox("name", 0, Str("KEEP")), FullBox("data", 1, Cat({W().B32(0).b, Str("keep me")}))})));
    items.push_back(Mp4DataItem("covr", 13, JpegImage(800, 9)));
    Bytes ilst;
    for (const auto& i : items) ilst.insert(ilst.end(), i.begin(), i.end());
    const Bytes hdlr = FullBox("hdlr", 0, Cat({W().B32(0).b, Str("mdir"), Str("appl"), Bytes(9, 0)}));
    Bytes meta = Cat({hdlr, Box("ilst", ilst)});
    if (spec.freeInMeta != 0) meta = Cat({meta, Box("free", Bytes(spec.freeInMeta - 8, 0))});
    return Box("udta", FullBox("meta", 0, meta));
}

Bytes Mp4Build(const Mp4Spec& spec, const std::vector<Bytes>& samples) {
    const Bytes ftyp = Box("ftyp", Cat({Str("M4A "), W().B32(0).b, Str("M4A mp42isom")}));
    Bytes data;
    for (const auto& s : samples) data.insert(data.end(), s.begin(), s.end());
    const Bytes mdat = Box("mdat", data);
    const auto moov = [&](std::uint64_t dataStart) {
        const int n = static_cast<int>(samples.size());
        W stsz;
        stsz.B32(0).B32(0).B32(static_cast<std::uint32_t>(n));
        for (const auto& s : samples) stsz.B32(static_cast<std::uint32_t>(s.size()));
        std::vector<std::uint64_t> offsets;
        std::uint64_t at = dataStart;
        for (int i = 0; i < n; ++i) {
            if (i % spec.perChunk == 0) offsets.push_back(at);
            at += samples[static_cast<size_t>(i)].size();
        }
        W chunks;
        chunks.B32(0).B32(static_cast<std::uint32_t>(offsets.size()));
        for (const auto o : offsets) {
            if (spec.co64) {
                chunks.B64(o);
            } else {
                chunks.B32(static_cast<std::uint32_t>(o));
            }
        }
        W stsc;
        const int full = n / spec.perChunk;
        const int rest = n % spec.perChunk;
        stsc.B32(0).B32(rest != 0 && full != 0 ? 2 : 1).B32(1).B32(static_cast<std::uint32_t>(full != 0 ? spec.perChunk : rest)).B32(1);
        if (rest != 0 && full != 0) stsc.B32(static_cast<std::uint32_t>(full + 1)).B32(static_cast<std::uint32_t>(rest)).B32(1);
        const Bytes stbl = Box("stbl", Cat({FullBox("stsd", 0, Cat({W().B32(1).b, Mp4aEntry()})),
                                            FullBox("stts", 0, W().B32(1).B32(static_cast<std::uint32_t>(n)).B32(1024).b), Box("stsc", stsc.b),
                                            Box("stsz", stsz.b), Box(spec.co64 ? "co64" : "stco", chunks.b)}));
        const Bytes minf = Box("minf", Cat({FullBox("smhd", 0, W().B16(0).B16(0).b),
                                            Box("dinf", FullBox("dref", 0, Cat({W().B32(1).b, FullBox("url ", 1, {})}))), stbl}));
        const Bytes mdhd = FullBox("mdhd", 0, W().B32(0).B32(0).B32(44100).B32(static_cast<std::uint32_t>(n) * 1024).B16(0x55C4).B16(0).b);
        const Bytes hdlr = FullBox("hdlr", 0, Cat({W().B32(0).b, Str("soun"), Bytes(12, 0), Str("SoundHandler"), {0}}));
        const Bytes tkhd = FullBox("tkhd", 7, Cat({W().B32(0).B32(0).B32(1).B32(0).B32(static_cast<std::uint32_t>(n) * 1024).b, Bytes(8, 0),
                                                   W().B16(0).B16(0).B16(0x0100).B16(0).b, Bytes(36, 0), Bytes(8, 0)}));
        const Bytes trak = Box("trak", Cat({tkhd, Box("mdia", Cat({mdhd, hdlr, minf}))}));
        const Bytes mvhd = FullBox("mvhd", 0, Cat({W().B32(0).B32(0).B32(44100).B32(static_cast<std::uint32_t>(n) * 1024).B32(0x00010000).B16(0x0100).b,
                                                   Bytes(10, 0), Bytes(36, 0), Bytes(24, 0), W().B32(2).b}));
        return Box("moov", Cat({mvhd, trak, spec.tags ? Mp4Meta(spec) : Bytes{}}));
    };
    const size_t moovSize = moov(0).size();
    if (spec.moovFirst) return Cat({ftyp, moov(ftyp.size() + moovSize + 8), mdat});
    return Cat({ftyp, mdat, moov(ftyp.size() + 8)});
}

struct BoxInfo {
    std::string type;
    size_t offset = 0;
    size_t size = 0;
    size_t header = 8;
};

bool ListBoxes(const Bytes& b, size_t begin, size_t end, std::vector<BoxInfo>& out, std::string& error) {
    size_t at = begin;
    while (at < end) {
        if (end - at < 8) {
            error = "a box is cut at " + std::to_string(at);
            return false;
        }
        BoxInfo box;
        box.offset = at;
        box.size = Be32At(b, at);
        box.type.assign(reinterpret_cast<const char*>(b.data() + at + 4), 4);
        if (box.size == 1) {
            if (end - at < 16) {
                error = "a 64-bit box is cut";
                return false;
            }
            box.size = static_cast<size_t>(Be64At(b, at + 8));
            box.header = 16;
        } else if (box.size == 0) {
            box.size = end - at;
        }
        if (box.size < box.header || box.size > end - at) {
            error = "box '" + box.type + "' overruns its parent";
            return false;
        }
        out.push_back(box);
        at += box.size;
    }
    return true;
}

const BoxInfo* ChildBox(const std::vector<BoxInfo>& list, std::string_view type) {
    for (const auto& b : list) {
        if (b.type == type) return &b;
    }
    return nullptr;
}

bool OpenBox(const Bytes& b, const BoxInfo& box, std::vector<BoxInfo>& children, std::string& error, size_t skip = 0) {
    children.clear();
    return ListBoxes(b, box.offset + box.header + skip, box.offset + box.size, children, error);
}

// The audio samples of the first track, located through stsc/stsz/stco|co64 exactly as a player does.
bool Mp4Samples(const Bytes& b, std::vector<Bytes>& samples, std::string& error) {
    std::vector<BoxInfo> top;
    if (!ListBoxes(b, 0, b.size(), top, error)) return false;
    const BoxInfo* moov = ChildBox(top, "moov");
    if (moov == nullptr) {
        error = "no moov";
        return false;
    }
    std::vector<BoxInfo> list;
    const BoxInfo* node = moov;
    for (const char* name : {"trak", "mdia", "minf", "stbl"}) {
        if (!OpenBox(b, *node, list, error)) return false;
        node = ChildBox(list, name);
        if (node == nullptr) {
            error = std::string("no ") + name;
            return false;
        }
    }
    if (!OpenBox(b, *node, list, error)) return false;
    const BoxInfo* stsz = ChildBox(list, "stsz");
    const BoxInfo* stsc = ChildBox(list, "stsc");
    const BoxInfo* stco = ChildBox(list, "stco");
    const BoxInfo* co64 = ChildBox(list, "co64");
    if (stsz == nullptr || stsc == nullptr || (stco == nullptr && co64 == nullptr)) {
        error = "sample tables missing";
        return false;
    }
    const size_t count = Be32At(b, stsz->offset + 16);
    std::vector<size_t> sizes;
    for (size_t i = 0; i < count; ++i) sizes.push_back(Be32At(b, stsz->offset + 20 + 4 * i));
    const BoxInfo* co = stco != nullptr ? stco : co64;
    const size_t chunks = Be32At(b, co->offset + 12);
    const size_t entries = Be32At(b, stsc->offset + 12);
    size_t sample = 0;
    samples.clear();
    for (size_t c = 0; c < chunks; ++c) {
        size_t perChunk = 0;
        for (size_t e = 0; e < entries; ++e) {
            if (Be32At(b, stsc->offset + 16 + 12 * e) <= c + 1) perChunk = Be32At(b, stsc->offset + 20 + 12 * e);
        }
        size_t at = stco != nullptr ? Be32At(b, co->offset + 16 + 4 * c) : static_cast<size_t>(Be64At(b, co->offset + 16 + 8 * c));
        for (size_t k = 0; k < perChunk && sample < sizes.size(); ++k) {
            if (at > b.size() || sizes[sample] > b.size() - at) {
                error = "a sample lies outside the file";
                return false;
            }
            samples.emplace_back(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + sizes[sample]));
            at += sizes[sample++];
        }
    }
    return true;
}

Sample MakeMp4(const Mp4Spec& spec, std::string name) {
    Sample s;
    s.name = std::move(name);
    s.ext = L"m4a";
    s.format = L"MP4";
    const std::vector<Bytes> samples = Mp4SampleData(spec.samples);
    s.bytes = Mp4Build(spec, samples);
    s.caps.webp = false;
    s.caps.pictureMeta = false;
    s.caps.colon = false;
    s.caps.numeric = true;
    const bool foreign = spec.tags;
    s.verify = [samples, foreign](const Bytes& b) -> std::string {
        std::vector<Bytes> got;
        std::string error;
        if (!Mp4Samples(b, got, error)) return error;
        if (got != samples) return "the audio samples moved or changed (chunk offsets are wrong)";
        if (foreign && (Find(b, Str("xyz1")) == std::string::npos || Find(b, Str("keep me")) == std::string::npos)) return "a foreign atom was lost";
        std::vector<BoxInfo> top;
        if (!ListBoxes(b, 0, b.size(), top, error)) return error;
        return {};
    };
    return s;
}

// RIFF, AIFF, DSDIFF ----------------------------------------------------------------------------------------------------

Bytes Chunk(std::string_view id, const Bytes& data, bool bigEndian) {
    W w;
    w.S(id);
    if (bigEndian) {
        w.B32(static_cast<std::uint32_t>(data.size()));
    } else {
        w.L32(static_cast<std::uint32_t>(data.size()));
    }
    w.Add(data);
    if ((data.size() & 1) != 0) w.U8(0);
    return w.b;
}

struct IffChunk {
    std::string id;
    size_t offset = 0;
    size_t size = 0; // payload
};

bool ListIff(const Bytes& b, bool bigEndian, std::vector<IffChunk>& out, std::string& error) {
    out.clear();
    if (b.size() < 12) {
        error = "file too short";
        return false;
    }
    const size_t declared = bigEndian ? Be32At(b, 4) : Le32At(b, 4);
    if (declared + 8 != b.size() && declared + 9 != b.size()) {
        error = "the container size (" + std::to_string(declared) + ") does not match the file (" + std::to_string(b.size()) + ")";
        return false;
    }
    size_t at = 12;
    while (at < b.size()) {
        if (b.size() - at < 8) {
            error = "a chunk header is cut";
            return false;
        }
        IffChunk c;
        c.id.assign(reinterpret_cast<const char*>(b.data() + at), 4);
        c.offset = at;
        c.size = bigEndian ? Be32At(b, at + 4) : Le32At(b, at + 4);
        const size_t total = 8 + c.size + (c.size & 1);
        if (total > b.size() - at && !(c.size & 1 && 8 + c.size == b.size() - at)) {
            error = "chunk '" + c.id + "' overruns the file";
            return false;
        }
        out.push_back(c);
        at += total;
    }
    return true;
}

const IffChunk* FindChunk(const std::vector<IffChunk>& list, std::string_view id) {
    for (const auto& c : list) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

Bytes ChunkData(const Bytes& b, const IffChunk& c) {
    return Bytes(b.begin() + static_cast<std::ptrdiff_t>(c.offset + 8), b.begin() + static_cast<std::ptrdiff_t>(c.offset + 8 + c.size));
}

struct WavSpec {
    bool info = false;
    bool id3 = false;
    bool bext = false;
    bool ixml = false;
    std::string ixmlText = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><BWFXML><IXML_VERSION>1.5</IXML_VERSION><PROJECT>Caf\xC3\xA9</PROJECT></BWFXML>";
};

Sample MakeWav(const WavSpec& spec, std::string name) {
    Sample s;
    s.name = std::move(name);
    s.ext = L"wav";
    s.format = L"WAV";
    const Bytes fmt = W().L16(1).L16(2).L32(44100).L32(176400).L16(4).L16(16).b;
    const Bytes audio = Noise(40000, 500, false);
    const Bytes bext = Noise(602, 77);
    const Bytes ixml = Str(spec.ixmlText);
    W body;
    body.S("WAVE").Add(Chunk("fmt ", fmt, false));
    if (spec.bext) body.Add(Chunk("bext", bext, false));
    body.Add(Chunk("data", audio, false));
    if (spec.info) {
        const Bytes list = Cat({Str("INFO"), Chunk("INAM", Str(std::string("Old Title") + '\0'), false), Chunk("IART", Str(std::string("Old Artist") + '\0'), false)});
        body.Add(Chunk("LIST", list, false));
    }
    if (spec.id3) {
        body.Add(Chunk("id3 ", Id3Tag(4, {Id3Frame(4, "TIT2", Latin1Text("Old Title")), Id3Frame(4, "TPE1", Latin1Text("Old Artist"))}, 0), false));
    }
    if (spec.ixml) body.Add(Chunk("iXML", ixml, false));
    s.bytes = Cat({Str("RIFF"), W().L32(static_cast<std::uint32_t>(body.Size())).b, body.b});
    const bool hasBext = spec.bext;
    const bool hasIxml = spec.ixml;
    s.verify = [fmt, audio, bext, ixml, hasBext, hasIxml](const Bytes& b) -> std::string {
        std::vector<IffChunk> chunks;
        std::string error;
        if (!HasAt(b, 0, "RIFF") || !HasAt(b, 8, "WAVE")) return "not a RIFF/WAVE file";
        if (!ListIff(b, false, chunks, error)) return error;
        const IffChunk* f = FindChunk(chunks, "fmt ");
        const IffChunk* d = FindChunk(chunks, "data");
        if (f == nullptr || d == nullptr || ChunkData(b, *f) != fmt) return "fmt chunk changed";
        if (ChunkData(b, *d) != audio) return "the audio data changed";
        if (hasBext) {
            const IffChunk* e = FindChunk(chunks, "bext");
            if (e == nullptr || ChunkData(b, *e) != bext) return "the bext chunk was lost or changed";
        }
        if (hasIxml) {
            const IffChunk* e = FindChunk(chunks, "iXML");
            if (e == nullptr || ChunkData(b, *e) != ixml) return "the iXML chunk was lost or changed";
        }
        return {};
    };
    return s;
}

Sample MakeAiff(bool withId3) {
    Sample s;
    s.name = withId3 ? "aiff-id3" : "aiff-plain";
    s.ext = L"aif";
    s.format = L"AIFF";
    const Bytes audio = Noise(40000, 600, false);
    const Bytes comm = W().B16(2).B32(10000).B16(16).B16(0x400E).B64(0xAC44000000000000ull).b;
    W body;
    body.S("AIFF").Add(Chunk("COMM", comm, true)).Add(Chunk("SSND", Cat({W().B32(0).B32(0).b, audio}), true));
    if (withId3) body.Add(Chunk("ID3 ", Id3Tag(4, {Id3Frame(4, "TIT2", Latin1Text("Old Title"))}, 0), true));
    s.bytes = Cat({Str("FORM"), W().B32(static_cast<std::uint32_t>(body.Size())).b, body.b});
    s.verify = [comm, audio](const Bytes& b) -> std::string {
        std::vector<IffChunk> chunks;
        std::string error;
        if (!HasAt(b, 0, "FORM") || !HasAt(b, 8, "AIFF")) return "not an AIFF file";
        if (!ListIff(b, true, chunks, error)) return error;
        const IffChunk* c = FindChunk(chunks, "COMM");
        const IffChunk* d = FindChunk(chunks, "SSND");
        if (c == nullptr || d == nullptr || ChunkData(b, *c) != comm) return "COMM chunk changed";
        const Bytes ssnd = ChunkData(b, *d);
        if (ssnd.size() != 8 + audio.size() || !std::equal(audio.begin(), audio.end(), ssnd.begin() + 8)) return "the sound data changed";
        return {};
    };
    return s;
}

// Raw audio formats tagged with APEv2 or ID3 --------------------------------------------------------------------------------

std::string RawVerify(const Bytes& b, const Bytes& original) {
    const size_t at = Find(b, original);
    if (at == std::string::npos) return "the audio data moved or changed";
    if (at != 0) {
        int major = 0;
        size_t size = 0;
        std::vector<Id3Item> items;
        std::string error;
        if (!ParseId3(b, major, size, items, error)) return error;
        if (size != at) return "the ID3v2 tag does not end where the audio starts";
    }
    const size_t tail = b.size() - at - original.size();
    if (tail != 0 && !(tail >= 32 && HasAt(b, b.size() - 32, "APETAGEX")) && !(tail == 128 && HasAt(b, b.size() - 128, "TAG")) &&
        !(tail > 128 && HasAt(b, b.size() - 128, "TAG"))) {
        return "unexpected bytes after the audio data";
    }
    return {};
}

Sample MakeRaw(std::string name, std::wstring ext, std::wstring format, Bytes bytes) {
    Sample s;
    s.name = std::move(name);
    s.ext = std::move(ext);
    s.format = std::move(format);
    s.bytes = bytes;
    s.verify = [bytes](const Bytes& b) { return RawVerify(b, bytes); };
    return s;
}

Sample MakeWavPack(bool tagged) {
    W w;
    for (unsigned i = 0; i < 4; ++i) {
        const Bytes body = Noise(160 + i * 10, 700 + i);
        w.S("wvpk").L32(static_cast<std::uint32_t>(24 + body.size())).L16(0x0410).U8(0).U8(0).L32(88200).L32(i * 22050).L32(22050).L32(0x4801801u).L32(0).Add(body);
    }
    Bytes bytes = w.b;
    if (tagged) bytes = Cat({bytes, ApeTagBytes({{"Title", "Old Title"}, {"Artist", "Old Artist"}})});
    Sample s = MakeRaw(tagged ? "wavpack-tagged" : "wavpack", L"wv", L"WavPack", w.b);
    s.bytes = bytes;
    s.caps.maxPictures = 2;
    s.caps.pictureMeta = false;
    return s;
}

Sample MakeMonkeys() {
    W w;
    w.S("MAC ").L16(3990).L16(0).L32(52).L32(24).L32(0).L32(0).L32(600).L32(0).L32(0).Zero(16);
    w.L16(2000).L16(0).L32(73728).L32(44100).L32(2).L16(16).L16(2).L32(44100);
    w.Add(Noise(600, 800));
    Sample s = MakeRaw("monkeys", L"ape", L"APE", w.b);
    s.caps.maxPictures = 2;
    s.caps.pictureMeta = false;
    return s;
}

Sample MakeMusepack() {
    W w;
    w.S("MP+").U8(7).L32(40).L32(0).Zero(20);
    w.Add(Noise(700, 900));
    Sample s = MakeRaw("musepack", L"mpc", L"Musepack", w.b);
    s.caps.maxPictures = 2;
    s.caps.pictureMeta = false;
    return s;
}

Sample MakeTta() {
    W w;
    w.S("TTA1").L16(1).L16(2).L16(16).L32(44100).L32(44100).L32(0);
    w.Add(Noise(700, 1000));
    Sample s = MakeRaw("tta", L"tta", L"TrueAudio", w.b);
    return s;
}

// ASF and WMA -----------------------------------------------------------------------------------------------------------

const Bytes kAsfHeaderGuid = {0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11, 0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C};
const Bytes kAsfDataGuid = {0x36, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11, 0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C};
const Bytes kAsfFileGuid = {0xA1, 0xDC, 0xAB, 0x8C, 0x47, 0xA9, 0xCF, 0x11, 0x8E, 0xE4, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65};
const Bytes kAsfStreamGuid = {0x91, 0x07, 0xDC, 0xB7, 0xB7, 0xA9, 0xCF, 0x11, 0x8E, 0xE6, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65};
const Bytes kAsfAudioGuid = {0x40, 0x9E, 0x69, 0xF8, 0x4D, 0x5B, 0xCF, 0x11, 0xA8, 0xFD, 0x00, 0x80, 0x5F, 0x5C, 0x44, 0x2B};
const Bytes kAsfNoCorrectionGuid = {0x00, 0x57, 0xFB, 0x20, 0x55, 0x5B, 0xCF, 0x11, 0xA8, 0xFD, 0x00, 0x80, 0x5F, 0x5C, 0x44, 0x2B};
const Bytes kAsfExtensionGuid = {0xB5, 0x03, 0xBF, 0x5F, 0x2E, 0xA9, 0xCF, 0x11, 0x8E, 0xE3, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65};
const Bytes kAsfReservedGuid = {0x11, 0xD2, 0xD3, 0xAB, 0xBA, 0xA9, 0xCF, 0x11, 0x8E, 0xE6, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65};
const Bytes kAsfContentGuid = {0x33, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11, 0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C};
const Bytes kAsfExtendedGuid = {0x40, 0xA4, 0xD0, 0xD2, 0x07, 0xE3, 0xD2, 0x11, 0x97, 0xF0, 0x00, 0xA0, 0xC9, 0x5E, 0xA8, 0x50};

Bytes Utf16(std::wstring_view text, bool terminator) {
    Bytes out;
    for (const wchar_t c : text) {
        out.push_back(static_cast<std::uint8_t>(c & 0xFF));
        out.push_back(static_cast<std::uint8_t>((c >> 8) & 0xFF));
    }
    if (terminator) {
        out.push_back(0);
        out.push_back(0);
    }
    return out;
}

Bytes AsfObject(const Bytes& guid, const Bytes& payload) { return Cat({guid, W().L64(24 + payload.size()).b, payload}); }

Bytes AsfStringAttribute(std::wstring_view name, std::wstring_view value) {
    const Bytes n = Utf16(name, true);
    const Bytes v = Utf16(value, true);
    return Cat({W().L16(static_cast<std::uint16_t>(n.size())).b, n, W().L16(0).L16(static_cast<std::uint16_t>(v.size())).b, v});
}

Bytes AsfBinaryAttribute(std::wstring_view name, const Bytes& value) {
    const Bytes n = Utf16(name, true);
    return Cat({W().L16(static_cast<std::uint16_t>(n.size())).b, n, W().L16(1).L16(static_cast<std::uint16_t>(value.size())).b, value});
}

struct AsfSpec {
    bool tags = false;
    int packets = 20;
};

Sample MakeAsf(const AsfSpec& spec, std::string name) {
    Sample s;
    s.name = std::move(name);
    s.ext = L"wma";
    s.format = L"WMA";
    s.caps.maxPictures = 16;
    s.caps.joinsSingle = true;
    s.caps.unordered = true;
    const std::uint32_t packetSize = 600;
    const Bytes fileProps = Cat({Noise(16, 5), W().L64(0).L64(0).L64(static_cast<std::uint64_t>(spec.packets)).L64(50000000).L64(50000000).L64(3000).L32(2).L32(packetSize).L32(packetSize).L32(128000).b});
    const Bytes waveFormat = W().L16(0x0161).L16(2).L32(44100).L32(16000).L16(1485).L16(16).L16(10).Zero(10).b;
    const Bytes streamProps = Cat({kAsfAudioGuid, kAsfNoCorrectionGuid, W().L64(0).L32(static_cast<std::uint32_t>(waveFormat.size())).L32(0).L16(1).L32(0).b, waveFormat});
    std::vector<Bytes> objects;
    Bytes keepAttribute;
    objects.push_back(AsfObject(kAsfFileGuid, fileProps));
    objects.push_back(AsfObject(kAsfStreamGuid, streamProps));
    objects.push_back(AsfObject(kAsfExtensionGuid, Cat({kAsfReservedGuid, W().L16(6).L32(0).b})));
    if (spec.tags) {
        const Bytes title = Utf16(L"Old Title", true);
        const Bytes artist = Utf16(L"Old Artist", true);
        objects.push_back(AsfObject(kAsfContentGuid, Cat({W().L16(static_cast<std::uint16_t>(title.size())).L16(static_cast<std::uint16_t>(artist.size())).L16(0).L16(0).L16(0).b, title, artist})));
        const Bytes a = AsfStringAttribute(L"WM/AlbumTitle", L"Old Album");
        const Bytes b = AsfBinaryAttribute(L"MX/Keep", Noise(12, 77));
        keepAttribute = b;
        objects.push_back(AsfObject(kAsfExtendedGuid, Cat({W().L16(2).b, a, b})));
    }
    size_t headerSize = 30;
    for (const auto& o : objects) headerSize += o.size();
    W header;
    header.Add(kAsfHeaderGuid).L64(headerSize).L32(static_cast<std::uint32_t>(objects.size())).U8(1).U8(2);
    for (const auto& o : objects) header.Add(o);
    W data;
    for (int i = 0; i < spec.packets; ++i) data.Add(Noise(packetSize, 1200 + static_cast<std::uint32_t>(i)));
    const Bytes dataObject = AsfObject(kAsfDataGuid, Cat({Noise(16, 6), W().L64(static_cast<std::uint64_t>(spec.packets)).U8(1).U8(1).b, data.b}));
    s.bytes = Cat({header.b, dataObject});
    const std::uint64_t total = s.bytes.size();
    for (int i = 0; i < 8; ++i) s.bytes[70 + static_cast<size_t>(i)] = static_cast<std::uint8_t>(total >> (8 * i));
    s.verify = [dataObject, keepAttribute](const Bytes& b) -> std::string {
        if (b.size() < 30 || !std::equal(kAsfHeaderGuid.begin(), kAsfHeaderGuid.end(), b.begin())) return "not an ASF file";
        const size_t headerBytes = static_cast<size_t>(Le64At(b, 16));
        const size_t count = Le32At(b, 24);
        if (headerBytes < 30 || headerBytes > b.size()) return "the header object size is wrong";
        size_t at = 30;
        for (size_t i = 0; i < count; ++i) {
            if (headerBytes - at < 24) return "a header object is cut";
            const size_t size = static_cast<size_t>(Le64At(b, at + 16));
            if (size < 24 || size > headerBytes - at) return "a header object overruns the header";
            at += size;
        }
        if (at != headerBytes) return "the header objects do not fill the header";
        if (b.size() - headerBytes != dataObject.size() || !std::equal(dataObject.begin(), dataObject.end(), b.begin() + static_cast<std::ptrdiff_t>(headerBytes))) {
            return "the data object changed";
        }
        if (!keepAttribute.empty() && Find(b, keepAttribute) == std::string::npos) return "a foreign attribute was lost";
        return {};
    };
    return s;
}

// DSF and DSDIFF --------------------------------------------------------------------------------------------------------

Sample MakeDsf(bool tagged) {
    Sample s;
    s.name = tagged ? "dsf-tagged" : "dsf-plain";
    s.ext = L"dsf";
    s.format = L"DSF";
    s.sampleRate = 2822400;
    const Bytes audio = Noise(8192, 1300, false);
    const Bytes fmt = W().S("fmt ").L64(52).L32(1).L32(0).L32(2).L32(2).L32(2822400).L32(1).L64(8192 * 4).L32(4096).L32(0).b;
    const Bytes dataChunk = Cat({Str("data"), W().L64(12 + audio.size()).b, audio});
    const Bytes tag = tagged ? Id3Tag(4, {Id3Frame(4, "TIT2", Latin1Text("Old Title"))}, 0) : Bytes{};
    const std::uint64_t total = 28 + fmt.size() + dataChunk.size() + tag.size();
    const std::uint64_t metadata = tagged ? 28 + fmt.size() + dataChunk.size() : 0;
    s.bytes = Cat({Str("DSD "), W().L64(28).L64(total).L64(metadata).b, fmt, dataChunk, tag});
    s.verify = [fmt, dataChunk](const Bytes& b) -> std::string {
        if (b.size() < 28 + fmt.size() + dataChunk.size() || !HasAt(b, 0, "DSD ")) return "not a DSF file";
        const std::uint64_t declared = Le64At(b, 12);
        const std::uint64_t metadataAt = Le64At(b, 20);
        if (declared != b.size()) return "the declared file size is wrong";
        if (!std::equal(fmt.begin(), fmt.end(), b.begin() + 28)) return "fmt chunk changed";
        if (!std::equal(dataChunk.begin(), dataChunk.end(), b.begin() + static_cast<std::ptrdiff_t>(28 + fmt.size()))) return "the sound data changed";
        const std::uint64_t end = 28 + fmt.size() + dataChunk.size();
        if (metadataAt == 0 && b.size() != end) return "bytes after the data chunk without a metadata pointer";
        if (metadataAt != 0 && metadataAt != end) return "the metadata pointer is wrong";
        if (metadataAt != 0 && !HasAt(b, static_cast<size_t>(metadataAt), "ID3")) return "no ID3v2 tag at the metadata pointer";
        return {};
    };
    return s;
}

Sample MakeDsdiff(bool tagged) {
    Sample s;
    s.name = tagged ? "dsdiff-tagged" : "dsdiff-plain";
    s.ext = L"dff";
    s.format = L"DSDIFF";
    s.sampleRate = 2822400;
    const auto chunk = [](std::string_view id, const Bytes& data) {
        W w;
        w.S(id).B64(data.size()).Add(data);
        if ((data.size() & 1) != 0) w.U8(0);
        return w.b;
    };
    const Bytes audio = Noise(8192, 1400, false);
    const Bytes prop = chunk("PROP", Cat({Str("SND "), chunk("FS  ", W().B32(2822400).b), chunk("CHNL", Cat({W().B16(2).b, Str("SLFTSRGT")})),
                                          chunk("CMPR", Cat({Str("DSD "), W().U8(14).b, Str("not compressed"), {0}}))}));
    const Bytes ver = chunk("FVER", W().B32(0x01050000).b);
    const Bytes data = chunk("DSD ", audio);
    Bytes body = Cat({Str("DSD "), ver, prop, data});
    if (tagged) body = Cat({body, chunk("ID3 ", Id3Tag(4, {Id3Frame(4, "TIT2", Latin1Text("Old Title"))}, 0))});
    s.bytes = Cat({Str("FRM8"), W().B64(body.size()).b, body});
    s.verify = [data, prop, ver](const Bytes& b) -> std::string {
        if (b.size() < 16 || !HasAt(b, 0, "FRM8") || !HasAt(b, 12, "DSD ")) return "not a DSDIFF file";
        if (Be64At(b, 4) + 12 != b.size()) return "the root chunk size is wrong";
        if (Find(b, data) == std::string::npos) return "the sound data changed";
        if (Find(b, prop) == std::string::npos || Find(b, ver) == std::string::npos) return "a header chunk changed";
        size_t at = 16;
        while (at < b.size()) {
            if (b.size() - at < 12) return "a chunk header is cut";
            const std::uint64_t size = Be64At(b, at + 4);
            if (size > b.size() - at - 12) return "a chunk overruns the file";
            at += 12 + static_cast<size_t>(size) + static_cast<size_t>(size & 1);
        }
        return {};
    };
    return s;
}

// Matroska and WebM -----------------------------------------------------------------------------------------------------

Bytes EbmlId(std::uint32_t id) {
    W w;
    if (id > 0xFFFFFF) {
        w.B32(id);
    } else if (id > 0xFFFF) {
        w.B24(id);
    } else if (id > 0xFF) {
        w.B16(static_cast<std::uint16_t>(id));
    } else {
        w.U8(static_cast<std::uint8_t>(id));
    }
    return w.b;
}

Bytes EbmlSize(std::uint64_t n, int width = 0) {
    if (width == 0) {
        width = 1;
        while (width < 8 && n >= (1ull << (7 * width)) - 1) ++width;
    }
    const std::uint64_t coded = (1ull << (7 * width)) | n;
    Bytes out;
    for (int i = width - 1; i >= 0; --i) out.push_back(static_cast<std::uint8_t>((coded >> (8 * i)) & 0xFF));
    return out;
}

Bytes Ebml(std::uint32_t id, const Bytes& payload, int sizeWidth = 0) { return Cat({EbmlId(id), EbmlSize(payload.size(), sizeWidth), payload}); }

Bytes EbmlUInt(std::uint32_t id, std::uint64_t value, int width = 0) {
    if (width == 0) {
        width = 1;
        while (width < 8 && value >= (1ull << (8 * width))) ++width;
    }
    Bytes payload;
    for (int i = width - 1; i >= 0; --i) payload.push_back(static_cast<std::uint8_t>((value >> (8 * i)) & 0xFF));
    return Ebml(id, payload);
}

Bytes EbmlFloat(std::uint32_t id, double value) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return Ebml(id, W().B64(bits).b);
}

Bytes EbmlText(std::uint32_t id, std::string_view text) { return Ebml(id, Str(text)); }

struct MkvSpec {
    bool webm = false;
    bool seekHead = true;
    bool cues = true;
    bool tags = false;
    bool title = false; // a segment title in Info
    int clusters = 3;
};

struct MkvLayout {
    Bytes file;
    Bytes header;
    Bytes info;
    Bytes tracks;
    std::vector<Bytes> clusters;
};

MkvLayout BuildMkv(const MkvSpec& spec) {
    MkvLayout out;
    out.header = Ebml(0x1A45DFA3, Cat({EbmlUInt(0x4286, 1), EbmlUInt(0x42F7, 1), EbmlUInt(0x42F2, 4), EbmlUInt(0x42F3, 8),
                                       EbmlText(0x4282, spec.webm ? "webm" : "matroska"), EbmlUInt(0x4287, 4), EbmlUInt(0x4285, 2)}));
    Bytes info = Cat({EbmlUInt(0x2AD7B1, 1000000), EbmlFloat(0x4489, 2000.0), EbmlText(0x4D80, "mx test"), EbmlText(0x5741, "mx test")});
    if (spec.title) info = Cat({info, EbmlText(0x7BA9, "Segment Title")});
    out.info = Ebml(0x1549A966, info);
    const Bytes audio = Cat({EbmlFloat(0xB5, 48000.0), EbmlUInt(0x9F, 2)});
    out.tracks = Ebml(0x1654AE6B, Ebml(0xAE, Cat({EbmlUInt(0xD7, 1), EbmlUInt(0x73C5, 1), EbmlUInt(0x83, 2), EbmlText(0x86, "A_OPUS"), Ebml(0xE1, audio)})));
    for (int i = 0; i < spec.clusters; ++i) {
        Bytes content = EbmlUInt(0xE7, static_cast<std::uint64_t>(i) * 1000);
        for (int k = 0; k < 2; ++k) {
            const Bytes frame = Noise(120 + static_cast<size_t>(i * 7 + k * 11), 1500 + static_cast<std::uint32_t>(i * 2 + k));
            content = Cat({content, Ebml(0xA3, Cat({{0x81}, W().B16(static_cast<std::uint16_t>(k * 20)).b, {0x80}, frame}))});
        }
        out.clusters.push_back(Ebml(0x1F43B675, content));
    }
    const Bytes tags = spec.tags ? Ebml(0x1254C367, Ebml(0x7373, Cat({Ebml(0x63C0, {}), Ebml(0x67C8, Cat({EbmlText(0x45A3, "TITLE"), EbmlText(0x4487, "Old Title")})),
                                                                   Ebml(0x67C8, Cat({EbmlText(0x45A3, "MX_KEEP"), EbmlText(0x4487, "kept")}))})))
                                  : Bytes{};
    const auto seekHeadAt = [&](std::uint64_t infoAt, std::uint64_t tracksAt, std::uint64_t tagsAt, std::uint64_t cuesPosition) {
        if (!spec.seekHead) return Bytes{};
        const auto seek = [](std::uint32_t id, std::uint64_t position) { return Ebml(0x4DBB, Cat({Ebml(0x53AB, EbmlId(id)), EbmlUInt(0x53AC, position, 4)})); };
        Bytes entries = Cat({seek(0x1549A966, infoAt), seek(0x1654AE6B, tracksAt)});
        if (spec.tags) entries = Cat({entries, seek(0x1254C367, tagsAt)});
        if (spec.cues) entries = Cat({entries, seek(0x1C53BB6B, cuesPosition)});
        return Ebml(0x114D9B74, entries);
    };
    const auto cuesFor = [&](const std::vector<std::uint64_t>& clusterAt) {
        if (!spec.cues) return Bytes{};
        Bytes points;
        for (size_t i = 0; i < clusterAt.size(); ++i) {
            points = Cat({points, Ebml(0xBB, Cat({EbmlUInt(0xB3, i * 1000), Ebml(0xB7, Cat({EbmlUInt(0xF7, 1), EbmlUInt(0xF1, clusterAt[i], 4)}))}))});
        }
        return Ebml(0x1C53BB6B, points);
    };
    // The positions are stored with a fixed width, so the sizes of SeekHead and Cues do not depend on them.
    const Bytes padding = Ebml(0xEC, Bytes(60, 0));
    std::uint64_t at = seekHeadAt(0, 0, 0, 0).size() + padding.size();
    const std::uint64_t infoAt = at;
    at += out.info.size();
    const std::uint64_t tracksAt = at;
    at += out.tracks.size();
    const std::uint64_t tagsAt = at;
    at += tags.size();
    std::vector<std::uint64_t> clusterAt;
    for (const auto& c : out.clusters) {
        clusterAt.push_back(at);
        at += c.size();
    }
    Bytes body = Cat({seekHeadAt(infoAt, tracksAt, tagsAt, at), padding, out.info, out.tracks, tags});
    for (const auto& c : out.clusters) body = Cat({body, c});
    body = Cat({body, cuesFor(clusterAt)});
    out.file = Cat({out.header, EbmlId(0x18538067), EbmlSize(body.size(), 8), body});
    return out;
}

struct EbmlNode {
    std::uint32_t id = 0;
    size_t offset = 0;
    size_t header = 0;
    size_t size = 0;
};

bool ReadEbmlNode(const Bytes& b, size_t at, size_t end, EbmlNode& node, std::string& error) {
    if (at >= end) {
        error = "an element starts past its parent";
        return false;
    }
    const std::uint8_t first = b[at];
    int idLength = 1;
    while (idLength <= 4 && (first & (0x80 >> (idLength - 1))) == 0) ++idLength;
    if (idLength > 4 || end - at < static_cast<size_t>(idLength) + 1) {
        error = "a bad element id at " + std::to_string(at);
        return false;
    }
    node.id = 0;
    for (int i = 0; i < idLength; ++i) node.id = (node.id << 8) | b[at + static_cast<size_t>(i)];
    const size_t sizeAt = at + static_cast<size_t>(idLength);
    const std::uint8_t sizeFirst = b[sizeAt];
    int sizeLength = 1;
    while (sizeLength <= 8 && (sizeFirst & (0x80 >> (sizeLength - 1))) == 0) ++sizeLength;
    if (sizeLength > 8 || end - sizeAt < static_cast<size_t>(sizeLength)) {
        error = "a bad element size at " + std::to_string(sizeAt);
        return false;
    }
    std::uint64_t value = sizeFirst & (0xFFu >> sizeLength);
    bool unknown = value == (0xFFu >> sizeLength);
    for (int i = 1; i < sizeLength; ++i) {
        value = (value << 8) | b[sizeAt + static_cast<size_t>(i)];
        unknown = unknown && b[sizeAt + static_cast<size_t>(i)] == 0xFF;
    }
    if (unknown) {
        error = "an element of unknown size";
        return false;
    }
    node.offset = at;
    node.header = static_cast<size_t>(idLength + sizeLength);
    if (value > end - at - node.header) {
        error = "element " + std::to_string(node.id) + " overruns its parent";
        return false;
    }
    node.size = static_cast<size_t>(value);
    return true;
}

bool ListEbml(const Bytes& b, size_t begin, size_t end, std::vector<EbmlNode>& out, std::string& error) {
    out.clear();
    size_t at = begin;
    while (at < end) {
        EbmlNode node;
        if (!ReadEbmlNode(b, at, end, node, error)) return false;
        out.push_back(node);
        at = node.offset + node.header + node.size;
    }
    return true;
}

Bytes NodeBytes(const Bytes& b, const EbmlNode& n) { return Bytes(b.begin() + static_cast<std::ptrdiff_t>(n.offset), b.begin() + static_cast<std::ptrdiff_t>(n.offset + n.header + n.size)); }

std::uint64_t EbmlValue(const Bytes& b, const EbmlNode& n) {
    std::uint64_t v = 0;
    for (size_t i = 0; i < n.size; ++i) v = (v << 8) | b[n.offset + n.header + i];
    return v;
}

std::string MkvVerify(const Bytes& b, const MkvLayout& original) {
    std::string error;
    std::vector<EbmlNode> top;
    if (!ListEbml(b, 0, b.size(), top, error)) return error;
    if (top.size() != 2 || top[0].id != 0x1A45DFA3 || top[1].id != 0x18538067) return "the file is not EBML header + one segment";
    if (NodeBytes(b, top[0]) != original.header) return "the EBML header changed";
    const EbmlNode& segment = top[1];
    const size_t base = segment.offset + segment.header;
    std::vector<EbmlNode> children;
    if (!ListEbml(b, base, base + segment.size, children, error)) return error;
    std::vector<Bytes> clusters;
    std::vector<size_t> clusterAt;
    bool info = false;
    bool tracks = false;
    for (const auto& c : children) {
        if (c.id == 0x1549A966) info = NodeBytes(b, c) == original.info || info;
        if (c.id == 0x1654AE6B) tracks = NodeBytes(b, c) == original.tracks || tracks;
        if (c.id == 0x1F43B675) {
            clusters.push_back(NodeBytes(b, c));
            clusterAt.push_back(c.offset - base);
        }
    }
    if (!tracks) return "the Tracks element changed";
    if (clusters != original.clusters) return "the clusters changed";
    for (const auto& c : children) {
        if (c.id == 0x114D9B74) {
            std::vector<EbmlNode> seeks;
            if (!ListEbml(b, c.offset + c.header, c.offset + c.header + c.size, seeks, error)) return error;
            for (const auto& s : seeks) {
                if (s.id != 0x4DBB) continue;
                std::vector<EbmlNode> parts;
                if (!ListEbml(b, s.offset + s.header, s.offset + s.header + s.size, parts, error)) return error;
                Bytes target;
                std::uint64_t position = 0;
                for (const auto& p : parts) {
                    if (p.id == 0x53AB) target = Bytes(b.begin() + static_cast<std::ptrdiff_t>(p.offset + p.header), b.begin() + static_cast<std::ptrdiff_t>(p.offset + p.header + p.size));
                    if (p.id == 0x53AC) position = EbmlValue(b, p);
                }
                if (base + position + target.size() > b.size() || !std::equal(target.begin(), target.end(), b.begin() + static_cast<std::ptrdiff_t>(base + position))) {
                    return "a SeekHead entry points to the wrong place";
                }
            }
        }
        if (c.id == 0x1C53BB6B) {
            std::vector<EbmlNode> points;
            if (!ListEbml(b, c.offset + c.header, c.offset + c.header + c.size, points, error)) return error;
            for (const auto& cp : points) {
                std::vector<EbmlNode> parts;
                if (!ListEbml(b, cp.offset + cp.header, cp.offset + cp.header + cp.size, parts, error)) return error;
                for (const auto& tp : parts) {
                    if (tp.id != 0xB7) continue;
                    std::vector<EbmlNode> entries;
                    if (!ListEbml(b, tp.offset + tp.header, tp.offset + tp.header + tp.size, entries, error)) return error;
                    for (const auto& e : entries) {
                        if (e.id == 0xF1 && std::find(clusterAt.begin(), clusterAt.end(), static_cast<size_t>(EbmlValue(b, e))) == clusterAt.end()) return "a cue points to no cluster";
                    }
                }
            }
        }
    }
    if (!info) {
        // Info may be rewritten only when it carries a title; its timing fields must survive.
        const size_t at = Find(b, EbmlFloat(0x4489, 2000.0));
        if (at == std::string::npos) return "the Info element changed";
    }
    return {};
}

Sample MakeMkv(const MkvSpec& spec, std::string name) {
    Sample s;
    s.name = std::move(name);
    s.ext = spec.webm ? L"webm" : L"mka";
    s.format = spec.webm ? L"WebM" : L"Matroska";
    s.sampleRate = 48000;
    const MkvLayout layout = BuildMkv(spec);
    s.bytes = layout.file;
    s.verify = [layout](const Bytes& b) { return MkvVerify(b, layout); };
    return s;
}

std::vector<Sample> AllSamples() {
    std::vector<Sample> out;
    for (const auto kind : {Mp3Kind::None, Mp3Kind::V22, Mp3Kind::V23, Mp3Kind::V24, Mp3Kind::V1, Mp3Kind::Ape}) out.push_back(MakeMp3(kind));
    for (const auto kind : {FlacKind::Plain, FlacKind::NoPadding, FlacKind::Rich}) out.push_back(MakeFlac(kind));
    for (const auto kind : {OggKind::Vorbis, OggKind::Opus, OggKind::Speex, OggKind::Flac}) out.push_back(MakeOgg(kind));
    Mp4Spec first;
    first.tags = true;
    first.freeInMeta = 400;
    out.push_back(MakeMp4(first, "mp4-moov-first"));
    Mp4Spec last;
    last.moovFirst = false;
    last.tags = true;
    last.perChunk = 4;
    out.push_back(MakeMp4(last, "mp4-moov-last"));
    Mp4Spec wide;
    wide.co64 = true;
    wide.perChunk = 3;
    out.push_back(MakeMp4(wide, "mp4-co64-plain"));
    WavSpec plain;
    out.push_back(MakeWav(plain, "wav-plain"));
    WavSpec info;
    info.info = true;
    info.bext = true;
    info.ixml = true;
    out.push_back(MakeWav(info, "wav-info-bext-ixml"));
    WavSpec id3;
    id3.id3 = true;
    out.push_back(MakeWav(id3, "wav-id3"));
    out.push_back(MakeAiff(false));
    out.push_back(MakeAiff(true));
    out.push_back(MakeWavPack(false));
    out.push_back(MakeWavPack(true));
    out.push_back(MakeMonkeys());
    out.push_back(MakeMusepack());
    out.push_back(MakeTta());
    AsfSpec asfPlain;
    out.push_back(MakeAsf(asfPlain, "asf-plain"));
    AsfSpec asfTagged;
    asfTagged.tags = true;
    out.push_back(MakeAsf(asfTagged, "asf-tagged"));
    out.push_back(MakeDsf(false));
    out.push_back(MakeDsf(true));
    out.push_back(MakeDsdiff(false));
    out.push_back(MakeDsdiff(true));
    MkvSpec mkv;
    out.push_back(MakeMkv(mkv, "mkv-plain"));
    MkvSpec bare;
    bare.seekHead = false;
    bare.cues = false;
    out.push_back(MakeMkv(bare, "mkv-bare"));
    MkvSpec rich;
    rich.tags = true;
    rich.title = true;
    out.push_back(MakeMkv(rich, "mkv-tagged"));
    MkvSpec web;
    web.webm = true;
    out.push_back(MakeMkv(web, "webm-plain"));
    return out;
}

// Content and the contract ----------------------------------------------------------------------------------------------

using Names = std::vector<std::wstring>;

tags::Field MakeField(std::wstring name, Names values) {
    tags::Field f;
    f.name = std::move(name);
    f.values = std::move(values);
    return f;
}

tags::Info MakeInfo(std::vector<tags::Field> fields, std::vector<tags::Picture> pictures = {}) {
    tags::Info info;
    info.fields = std::move(fields);
    info.pictures = std::move(pictures);
    return info;
}

const tags::Field* FindField(const tags::Info& info, std::wstring_view name) {
    for (const auto& f : info.fields) {
        if (f.name == name) return &f;
    }
    return nullptr;
}

std::wstring Joined(const Names& values) {
    std::wstring out;
    for (size_t i = 0; i < values.size(); ++i) out += (i != 0 ? L" | " : L"") + values[i];
    return out;
}

std::wstring StandardValue(const std::wstring& name) {
    static const std::map<std::wstring, std::wstring> values = {
        {L"TITLE", L"Sample Title"},           {L"SUBTITLE", L"A Subtitle"},         {L"ARTIST", L"Sample Artist"},
        {L"ALBUM", L"Sample Album"},           {L"ALBUMARTIST", L"Album Artist"},    {L"TRACKNUMBER", L"3/12"},
        {L"DISCNUMBER", L"1/2"},               {L"DATE", L"2024-05-17"},             {L"GENRE", L"Rock"},
        {L"COMMENT", L"A comment"},            {L"COMPOSER", L"Composer Name"},      {L"LYRICIST", L"Lyricist Name"},
        {L"CONDUCTOR", L"Conductor Name"},     {L"PERFORMER", L"Performer Name"},    {L"LYRICS", L"Line one\nLine two"},
        {L"BPM", L"128"},                      {L"COPYRIGHT", L"(c) 2024 Someone"},  {L"LABEL", L"Record Label"},
        {L"ISRC", L"USRC17607839"},            {L"GROUPING", L"Grouping"},           {L"COMPILATION", L"1"},
        {L"LANGUAGE", L"eng"},                 {L"MOOD", L"Calm"},                   {L"ORIGINALDATE", L"1999"},
        {L"REMIXER", L"Remixer Name"},         {L"WORK", L"Work Title"},             {L"MOVEMENTNAME", L"Movement"},
        {L"MOVEMENTNUMBER", L"2"},             {L"MOVEMENTTOTAL", L"4"},             {L"DISCSUBTITLE", L"Disc Subtitle"},
        {L"MEDIA", L"CD"},                     {L"CATALOGNUMBER", L"CAT-001"},       {L"BARCODE", L"0123456789012"},
        {L"ASIN", L"B000000000"},              {L"INITIALKEY", L"Am"},               {L"TITLESORT", L"Title, Sample"},
        {L"ALBUMSORT", L"Album, Sample"},      {L"ARTISTSORT", L"Artist, Sample"},   {L"ALBUMARTISTSORT", L"Artist, Album"},
        {L"COMPOSERSORT", L"Name, Composer"},  {L"ENCODEDBY", L"Encoder"},           {L"ENCODING", L"LAME 3.100"},
    };
    const auto it = values.find(name);
    return it == values.end() ? L"value of " + name : it->second;
}

tags::Info StandardInfo() {
    tags::Info info;
    for (const auto& name : tags::StandardFields()) info.fields.push_back(MakeField(name, {StandardValue(name)}));
    return info;
}

const std::wstring kAccents = L"Caf\u00E9 na\u00EFve fa\u00E7ade \u00C5ngstr\u00F6m \u00DF \u0153";
const std::wstring kCjk = L"\u65E5\u672C\u8A9E\u306E\u30BF\u30A4\u30C8\u30EB \u4E2D\u6587\u6807\u9898 \uD55C\uAD6D\uC5B4";
const std::wstring kEmoji = L"Party \U0001F389 Music \U0001F3B6 \U0001D11E \U00020BB7";
const std::wstring kRtl = L"\u0645\u0631\u062D\u0628\u0627 \u05E9\u05DC\u05D5\u05DD";
const std::wstring kCombining = L"e\u0301 a\u0308 n\u0303 a\u0323\u0302 \u0041\u030A";
const std::wstring kLines = L"line one\nline two\r\nline three\n\nline five";

tags::Info UnicodeInfo() {
    return MakeInfo({MakeField(L"TITLE", {kAccents + L" / " + kCjk}), MakeField(L"ARTIST", {kEmoji}), MakeField(L"ALBUM", {kRtl + L" " + kCombining}),
                     MakeField(L"COMMENT", {kLines}), MakeField(L"LYRICS", {kAccents + L"\n" + kCjk + L"\n" + kEmoji + L"\n" + kRtl}),
                     MakeField(L"GENRE", {L"Caf\u00E9 Jazz"}), MakeField(L"MY UNICODE FIELD", {kCjk + kEmoji}), MakeField(L"COMPOSER", {kCombining})});
}

tags::Info CustomInfo(const Caps& caps) {
    tags::Info info = MakeInfo({MakeField(L"TITLE", {L"Custom fields"}), MakeField(L"My Custom Field", {L"first"}), MakeField(L"lower case name", {L"second"}),
                                MakeField(L"  Spaced Name  ", {L"third"}), MakeField(L"Punct.uation-1_2 (x) [y]", {L"fourth"}),
                                MakeField(L"REPLAYGAIN_TRACK_GAIN", {L"-6.50 dB"}), MakeField(L"REPLAYGAIN_TRACK_PEAK", {L"0.988553"}),
                                MakeField(L"MUSICBRAINZ_TRACKID", {L"b5a1c1f0-4d9e-4c3a-9f60-0123456789ab"}), MakeField(L"AB", {L"two letters"}),
                                MakeField(std::wstring(64, L'N'), {L"longest name"}), MakeField(L"Slash/Name", {L"with slash"})});
    if (caps.colon) info.fields.push_back(MakeField(L"Colon:Name", {L"with colon"}));
    return info;
}

// What the contract promises after Write(asked) answered `rejected`: names normalized and merged, empty values dropped,
// front covers first. Written independently of the engine.
tags::Info Expected(const tags::Info& asked, const Names& rejected) {
    std::map<std::wstring, Names> merged;
    for (const auto& f : asked.fields) {
        const std::wstring name = tags::NormalizeFieldName(f.name);
        if (name.empty() || std::find(rejected.begin(), rejected.end(), name) != rejected.end()) continue;
        for (const auto& v : f.values) {
            if (v.empty()) continue;
            auto& list = merged[name];
            if (std::find(list.begin(), list.end(), v) == list.end()) list.push_back(v);
        }
    }
    tags::Info out;
    const auto& standard = tags::StandardFields();
    for (const auto& name : standard) {
        const auto it = merged.find(name);
        if (it != merged.end() && !it->second.empty()) out.fields.push_back(MakeField(name, it->second));
    }
    for (const auto& [name, values] : merged) {
        if (!tags::IsStandardField(name) && !values.empty()) out.fields.push_back(MakeField(name, values));
    }
    std::vector<tags::Picture> front;
    std::vector<tags::Picture> others;
    for (size_t i = 0; i < asked.pictures.size(); ++i) {
        const std::wstring label = L"PICTURE " + std::to_wstring(i + 1);
        if (std::find(rejected.begin(), rejected.end(), label) != rejected.end()) continue;
        tags::Picture p = asked.pictures[i];
        p.mime = tags::ImageMimeType(p.data);
        (p.type == L"Front Cover" ? front : others).push_back(std::move(p));
    }
    out.pictures = front;
    out.pictures.insert(out.pictures.end(), others.begin(), others.end());
    return out;
}

std::string Brief(const std::wstring& text) {
    std::string s = Utf8(text);
    for (char& c : s) {
        if (c == '\n' || c == '\r') c = '~';
    }
    return s.size() > 60 ? s.substr(0, 57) + "..." : s;
}

std::string FirstDifference(const std::wstring& got, const std::wstring& want) {
    size_t i = 0;
    while (i < got.size() && i < want.size() && got[i] == want[i]) ++i;
    char buffer[128];
    std::snprintf(buffer, sizeof(buffer), "%zu vs %zu characters, first difference at %zu (U+%04X vs U+%04X)", got.size(), want.size(), i,
                  i < got.size() ? static_cast<unsigned>(got[i]) : 0u, i < want.size() ? static_cast<unsigned>(want[i]) : 0u);
    return buffer;
}

// Differences between what was asked (after Expected) and what Read returns; empty when they agree.
std::string Compare(const tags::Info& want, const tags::Info& got, const Caps& caps) {
    std::string out;
    const auto say = [&out](const std::string& text) {
        if (out.size() < 600) out += (out.empty() ? "" : "; ") + text;
    };
    for (const auto& f : want.fields) {
        const tags::Field* g = FindField(got, f.name);
        if (g == nullptr) {
            say("missing " + Utf8(f.name));
            continue;
        }
        Names a = g->values;
        Names b = f.values;
        if (caps.unordered) {
            std::sort(a.begin(), a.end());
            std::sort(b.begin(), b.end());
        }
        if (a != b) say(Utf8(f.name) + " is [" + Brief(Joined(g->values)) + "], expected [" + Brief(Joined(f.values)) + "] (" + FirstDifference(Joined(g->values), Joined(f.values)) + ")");
    }
    for (const auto& g : got.fields) {
        if (FindField(want, g.name) == nullptr) say("unexpected " + Utf8(g.name) + " = [" + Brief(Joined(g.values)) + "]");
    }
    if (want.pictures.size() != got.pictures.size()) {
        say("pictures: " + std::to_string(got.pictures.size()) + " read, " + std::to_string(want.pictures.size()) + " expected");
        return out;
    }
    std::vector<bool> taken(got.pictures.size(), false);
    for (size_t i = 0; i < want.pictures.size(); ++i) {
        const auto& a = want.pictures[i];
        size_t at = i;
        if (caps.unordered) {
            at = 0;
            while (at < got.pictures.size() && (taken[at] || got.pictures[at].data != a.data)) ++at;
            if (at == got.pictures.size()) at = i;
        }
        taken[at] = true;
        const auto& b = got.pictures[at];
        const std::string n = "picture " + std::to_string(i + 1);
        if (a.data != b.data) say(n + ": other bytes (" + std::to_string(b.data.size()) + " read, " + std::to_string(a.data.size()) + " expected)");
        if (a.mime != b.mime) say(n + ": mime " + Utf8(b.mime) + ", expected " + Utf8(a.mime));
        if (caps.pictureMeta && a.type != b.type) say(n + ": type [" + Utf8(b.type) + "], expected [" + Utf8(a.type) + "]");
        if (caps.pictureMeta && a.description != b.description) say(n + ": description [" + Brief(b.description) + "], expected [" + Brief(a.description) + "]");
    }
    if (caps.unordered && !want.pictures.empty() && want.pictures.front().type == L"Front Cover" && got.pictures.front().type != L"Front Cover") {
        say("the front cover is not the first picture");
    }
    return out;
}

// Text of about `chars` characters: accents, CJK, an emoji and right-to-left words, several lines; it ends with a letter.
std::wstring TextOf(size_t chars, std::uint32_t seed) {
    static const std::array<const wchar_t*, 8> words = {L"la", L"na\u00EFve", L"\u65E5\u672C", L"\U0001F3B6", L"caf\u00E9", L"sing", L"\u0645\u0631\u062D\u0628\u0627", L"x"};
    std::wstring out;
    std::uint32_t x = seed * 2654435761u + 12345u;
    while (out.size() < chars) {
        out += words[(x >> 16) % words.size()];
        out += (x >> 8) % 13 == 0 ? L"\n" : L" ";
        x = x * 1664525u + 1013904223u;
    }
    out.resize(std::max<size_t>(chars, 2));
    while (out.size() > 1 && (out.back() == L' ' || out.back() == L'\n' || (out.back() >= 0xD800 && out.back() <= 0xDFFF))) out.pop_back();
    out.back() = L'z';
    return out;
}

std::vector<tags::Picture> PictureSet(const Caps& caps) {
    std::vector<tags::Picture> list;
    list.push_back(MakePicture(JpegImage(3000, 1), L"Front Cover", L"front"));
    list.push_back(MakePicture(PngImage(2000, 2), L"Back Cover", L"back"));
    if (caps.maxPictures > 2) {
        list.push_back(MakePicture(GifImage(3), L"Artist", L"the artist"));
        list.push_back(MakePicture(BmpImage(4), L"Band Logo", L"logo \u65E5\u672C"));
        if (caps.webp) list.push_back(MakePicture(WebpImage(5), L"Illustration", L"illustration"));
    }
    return list;
}

Names Sorted(Names names) {
    std::sort(names.begin(), names.end());
    return names;
}

// One sample file and everything done to it. Every Put writes, then checks the contract: the status, the rejected names, the
// structure of the file and of its audio, what Read returns, no temporary file left, and that writing the same again is a
// no-op that leaves the bytes and the timestamps alone.
class Lab {
public:
    Lab(const Sample& sample, Path dir) : s_(sample), dir_(std::move(dir)), file_(dir_ / (FromUtf8(sample.name) + L"." + sample.ext)) {}

    const Path& File() const { return file_; }
    const Sample& S() const { return s_; }
    const tags::WriteResult& Last() const { return last_; }

    void Expect(bool ok, const std::string& what) const { Check(ok, s_.name + ": " + what); }

    void Reset() {
        SetFileAttributesW(Long(file_).c_str(), FILE_ATTRIBUTE_NORMAL);
        Expect(WriteAll(file_, s_.bytes), "the sample is written");
    }

    tags::Info Reading(const std::string& label, const tags::ReadOptions& options = {}) const {
        tags::Info info;
        std::wstring detail;
        const tags::Status status = tags::Read(file_, info, options, &detail);
        Expect(status == tags::Status::Ok, label + ": Read answers " + StatusName(status) + " " + Utf8(detail));
        return info;
    }

    void Sound(const std::string& label) const {
        const std::string v = s_.verify(Slurp(file_));
        Expect(v.empty(), label + ": the file is damaged: " + v);
    }

    void NoLeftovers(const std::string& label) const {
        const Names left = Leftovers(dir_);
        Expect(left.empty(), label + ": a temporary file is left: " + (left.empty() ? "" : Utf8(left.front())));
    }

    // `rejected`: the names the format cannot hold in this very request (the rest must be stored). A rejected field keeps
    // the value it had.
    tags::Info Put(const std::string& label, const tags::Info& asked, const Names& rejected = {}) {
        const Bytes before = Slurp(file_);
        const tags::Info previous = rejected.empty() ? tags::Info{} : Reading(label + " (before)");
        last_ = tags::Write(file_, asked);
        if (last_.status != tags::Status::Ok) {
            Expect(false, label + ": Write answers " + Describe(last_));
            Expect(Slurp(file_) == before, label + ": a failed Write changed the file");
            NoLeftovers(label);
            return Reading(label);
        }
        Expect(Sorted(last_.rejected) == Sorted(rejected), label + ": rejected is [" + Utf8(Joined(Sorted(last_.rejected))) + "], expected [" + Utf8(Joined(Sorted(rejected))) + "]");
        Sound(label);
        NoLeftovers(label);
        const tags::Info got = Reading(label);
        tags::Info base = asked;
        Names dropped = last_.rejected;
        for (const auto& name : last_.rejected) {
            const tags::Field* old = FindField(previous, name);
            if (old == nullptr) continue;
            base.fields.erase(std::remove_if(base.fields.begin(), base.fields.end(), [&](const tags::Field& f) { return tags::NormalizeFieldName(f.name) == name; }), base.fields.end());
            base.fields.push_back(*old);
            dropped.erase(std::remove(dropped.begin(), dropped.end(), name), dropped.end());
        }
        const std::string diff = Compare(Expected(base, dropped), got, s_.caps);
        Expect(diff.empty(), label + ": " + diff);

        const Bytes written = Slurp(file_);
        Times t0;
        GetTimes(file_, t0);
        const tags::WriteResult again = tags::Write(file_, asked);
        Times t1;
        GetTimes(file_, t1);
        Expect(again.status == tags::Status::Ok, label + ": the second Write answers " + Describe(again));
        Expect(Sorted(again.rejected) == Sorted(last_.rejected), label + ": the second Write rejects other names");
        Expect(Slurp(file_) == written, label + ": the second Write changed the bytes");
        Expect(SameTimes(t0, t1), label + ": the second Write touched the file");
        NoLeftovers(label);
        return got;
    }

private:
    const Sample& s_;
    Path dir_;
    Path file_;
    tags::WriteResult last_;
};

bool ContainsAll(const std::wstring& text, const Names& parts) {
    return std::all_of(parts.begin(), parts.end(), [&](const std::wstring& p) { return text.find(p) != std::wstring::npos; });
}

bool OrderedLikeContract(const tags::Info& info) {
    const auto& standard = tags::StandardFields();
    size_t position = 0;
    bool custom = false;
    std::wstring previous;
    for (const auto& f : info.fields) {
        if (f.values.empty() || f.name != tags::NormalizeFieldName(f.name)) return false;
        for (const auto& v : f.values) {
            if (v.empty()) return false;
        }
        const auto it = std::find(standard.begin(), standard.end(), f.name);
        if (it != standard.end()) {
            const size_t at = static_cast<size_t>(it - standard.begin());
            if (custom || at < position) return false;
            position = at;
        } else {
            if (custom && f.name <= previous) return false;
            custom = true;
            previous = f.name;
        }
    }
    return true;
}

// Reading and the first no-op: what Read returns for a sample written back must leave the file alone.
void CheckInitial(Lab& lab) {
    const Sample& s = lab.S();
    lab.Reset();
    const tags::Info info = lab.Reading("initial");
    lab.Expect(info.format == s.format, "format is [" + Utf8(info.format) + "], expected [" + Utf8(s.format) + "]");
    lab.Expect(info.audio.sampleRate == s.sampleRate, "sample rate is " + std::to_string(info.audio.sampleRate));
    lab.Expect(info.audio.channels == s.channels, "channels is " + std::to_string(info.audio.channels));
    lab.Expect(info.audio.lengthMs > 0, "length is " + std::to_string(info.audio.lengthMs));
    lab.Expect(!info.readOnly, "the sample is not read-only");
    lab.Expect(OrderedLikeContract(info), "the fields are not ordered as StandardFields() then alphabetically");
    lab.Expect(tags::Supports(lab.File()), "Supports knows the extension");

    const Bytes before = Slurp(lab.File());
    Times t0;
    GetTimes(lab.File(), t0);
    const tags::WriteResult same = tags::Write(lab.File(), info);
    Times t1;
    GetTimes(lab.File(), t1);
    lab.Expect(same.status == tags::Status::Ok && same.rejected.empty(), "writing back what was read answers " + Describe(same));
    lab.Expect(Slurp(lab.File()) == before, "writing back what was read changed the file");
    lab.Expect(SameTimes(t0, t1), "writing back what was read touched the file");

    const tags::Info quick = lab.Reading("initial without audio", {true, false});
    lab.Expect(quick.audio.lengthMs == 0 && quick.audio.sampleRate == 0 && quick.audio.channels == 0, "audio=false still returns audio properties");
    lab.Expect(quick.fields.size() == info.fields.size() && quick.pictures.size() == info.pictures.size(), "audio=false changes the tags");
    const tags::Info bare = lab.Reading("initial without pictures", {false, true});
    lab.Expect(bare.pictures.empty(), "pictures=false still returns pictures");
    lab.Expect(bare.fields.size() == info.fields.size() && bare.audio.sampleRate == info.audio.sampleRate, "pictures=false changes the rest");
}

void CheckStandard(Lab& lab) {
    lab.Put("standard fields", StandardInfo());
    tags::Info variant = StandardInfo();
    for (auto& f : variant.fields) {
        if (f.name == L"TITLE") f.name = L"  title ";
        if (f.name == L"ARTIST") f.name = L"Artist";
        if (f.name == L"ALBUM") f.values = {L"Sample Album", L"", L"Sample Album"};
    }
    variant.fields.push_back(MakeField(L"genre", {L"Rock"}));
    variant.fields.push_back(MakeField(L"EMPTY ONE", {L""}));
    variant.fields.push_back(MakeField(L"NO VALUE", {}));
    const Bytes before = Slurp(lab.File());
    const tags::WriteResult r = tags::Write(lab.File(), variant);
    lab.Expect(r.status == tags::Status::Ok && r.rejected.empty(), "the same content under other spellings answers " + Describe(r));
    lab.Expect(Slurp(lab.File()) == before, "the same content under other spellings changed the file");
    tags::Info invalid = StandardInfo();
    invalid.fields.push_back(MakeField(L"BAD=NAME", {L"x"}));
    invalid.fields.push_back(MakeField(L"TILDE~NAME", {L"x"}));
    invalid.fields.push_back(MakeField(L"", {L"x"}));
    invalid.fields.push_back(MakeField(L"NA\u00EFVE", {L"x"}));
    invalid.fields.push_back(MakeField(std::wstring(65, L'A'), {L"x"}));
    const tags::WriteResult bad = tags::Write(lab.File(), invalid);
    lab.Expect(bad.status == tags::Status::Ok, "invalid names: " + Describe(bad));
    lab.Expect(Sorted(bad.rejected) == Sorted({L"BAD=NAME", L"TILDE~NAME", L"", L"NA\u00EFVE", std::wstring(65, L'A')}), "invalid names are rejected: " + Describe(bad));
    lab.Expect(Slurp(lab.File()) == before, "invalid names changed the file");
}

void CheckUnicode(Lab& lab) {
    lab.Put("unicode", UnicodeInfo());
    lab.Put("unicode again with other text", MakeInfo({MakeField(L"TITLE", {L"\u3053\u3093\u306B\u3061\u306F \U0001F600"}), MakeField(L"ARTIST", {L"\u00C9douard"}), MakeField(L"COMMENT", {L"a\nb"})}));
    // Lone surrogates and NUL cannot be encoded by any format: they are scrubbed, never stored half.
    std::wstring dirty = L"ok";
    dirty += wchar_t(0xD800);
    dirty += L"lone";
    dirty += wchar_t(0xDC01);
    dirty += wchar_t(0);
    dirty += L"z";
    dirty += wchar_t(0);
    dirty += L"end";
    tags::Info scrub = MakeInfo({MakeField(L"TITLE", {dirty}), MakeField(L"ARTIST", {L"\uFEFFbom first"})});
    const tags::WriteResult r = tags::Write(lab.File(), scrub);
    lab.Expect(r.status == tags::Status::Ok, "lone surrogates: " + Describe(r));
    const tags::Info got = lab.Reading("lone surrogates");
    const tags::Field* title = FindField(got, L"TITLE");
    lab.Expect(title != nullptr && title->values.size() == 1 && title->values[0].find(L"lone") != std::wstring::npos && title->values[0].find(wchar_t(0xD800)) == std::wstring::npos &&
                   title->values[0].find(wchar_t(0xDC01)) == std::wstring::npos && title->values[0].find(L'\0') == std::wstring::npos,
               "lone surrogates or NUL survived: [" + (title != nullptr && !title->values.empty() ? Brief(title->values[0]) : std::string("missing")) + "]");
    const tags::Field* artist = FindField(got, L"ARTIST");
    lab.Expect(artist != nullptr && artist->values.size() == 1 && artist->values[0] == L"bom first", "the leading BOM is not removed");
    lab.Sound("lone surrogates");
}

void CheckMultiAndCustom(Lab& lab) {
    const Caps& caps = lab.S().caps;
    tags::Info multi = MakeInfo({MakeField(L"TITLE", {L"One title"}), MakeField(L"ARTIST", {L"First Artist", L"Second Artist", L"Third \u65E5\u672C"}),
                                 MakeField(L"GENRE", {L"Rock", L"Pop"}), MakeField(L"My Tags", {L"alpha", L"beta", L"gamma"}),
                                 MakeField(L"COMPOSER", {L"Same", L"Same", L"Other"})});
    if (!caps.joinsSingle) {
        lab.Put("several values", multi);
    } else {
        tags::Info rest = multi;
        rest.fields.erase(std::remove_if(rest.fields.begin(), rest.fields.end(), [](const tags::Field& f) { return f.name == L"ARTIST"; }), rest.fields.end());
        lab.Put("several values", rest);
        const tags::WriteResult r = tags::Write(lab.File(), multi);
        lab.Expect(r.status == tags::Status::Ok && r.rejected.empty(), "several values with several artists: " + Describe(r));
        const tags::Info got = lab.Reading("several artists");
        const tags::Field* artist = FindField(got, L"ARTIST");
        lab.Expect(artist != nullptr && artist->values.size() == 1 && ContainsAll(artist->values[0], {L"First Artist", L"Second Artist", L"Third \u65E5\u672C"}),
                   "several artists are joined into one value");
        lab.Sound("several artists");
    }
    lab.Put("custom fields", CustomInfo(caps));
    tags::Info custom = CustomInfo(caps);
    custom.fields.push_back(MakeField(L"MY CUSTOM FIELD", {L"merged with the first spelling"}));
    const tags::WriteResult merged = tags::Write(lab.File(), custom);
    lab.Expect(merged.status == tags::Status::Ok, "merged names: " + Describe(merged));
    const tags::Info got = lab.Reading("merged names");
    const tags::Field* field = FindField(got, L"MY CUSTOM FIELD");
    Names values = field != nullptr ? field->values : Names();
    if (caps.unordered) std::sort(values.begin(), values.end());
    lab.Expect(field != nullptr && values == Names({L"first", L"merged with the first spelling"}), "two spellings of a name are merged: " + (field != nullptr ? Brief(Joined(field->values)) : std::string("missing")));
    lab.Sound("merged names");
    // Removing the custom fields and keeping one standard field.
    lab.Put("custom fields removed", MakeInfo({MakeField(L"TITLE", {L"Only title"})}));
}

tags::Info WithPictures(std::vector<tags::Picture> pictures, const std::wstring& title = L"With pictures") {
    return MakeInfo({MakeField(L"TITLE", {title}), MakeField(L"ARTIST", {L"Cover Artist"})}, std::move(pictures));
}

void CheckReadPicture(const Lab& lab, const std::string& label) {
    const tags::Info all = lab.Reading(label + " (all)");
    tags::Picture one;
    one.data = {1, 2, 3};
    const tags::Status status = tags::ReadPicture(lab.File(), one);
    lab.Expect(status == tags::Status::Ok, label + ": ReadPicture answers " + StatusName(status));
    if (all.pictures.empty()) {
        lab.Expect(one.data.empty(), label + ": ReadPicture returns a picture although the file has none");
        return;
    }
    const tags::Picture& first = all.pictures.front();
    lab.Expect(one.data == first.data, label + ": ReadPicture does not return the first picture of Read (" + std::to_string(one.data.size()) + " bytes, expected " +
                                           std::to_string(first.data.size()) + ")");
    lab.Expect(one.mime == first.mime && one.type == first.type && one.description == first.description, label + ": ReadPicture returns other details than Read");
}

void CheckPictures(Lab& lab) {
    const Caps& caps = lab.S().caps;
    lab.Reset();
    const Bytes jpeg = JpegImage(3000, 11);
    const Bytes png = PngImage(2500, 12);
    lab.Put("one JPEG", WithPictures({MakePicture(jpeg, L"Front Cover", L"cover")}));
    CheckReadPicture(lab, "one JPEG");
    lab.Put("PNG replaces JPEG", WithPictures({MakePicture(png, L"Front Cover", L"png cover")}));
    CheckReadPicture(lab, "one PNG");
    const std::vector<tags::Picture> set = PictureSet(caps);
    lab.Put("several pictures", WithPictures(set));
    CheckReadPicture(lab, "several pictures");
    std::vector<tags::Picture> shuffled(set.rbegin(), set.rend());
    lab.Put("pictures in the reverse order", WithPictures(shuffled));
    CheckReadPicture(lab, "reverse order");
    lab.Put("one picture left", WithPictures({set.front()}));
    // Without a front cover the first picture is the one a player shows.
    if (caps.maxPictures > 2) {
        lab.Put("no front cover", WithPictures({set[1], set[2]}));
        CheckReadPicture(lab, "no front cover");
    }
    const tags::Picture retypedFirst = caps.maxPictures > 2 ? MakePicture(jpeg, L"Leaflet Page", L"page \u65E5\u672C") : MakePicture(jpeg, L"Back Cover", L"page \u65E5\u672C");
    lab.Put("picture type and description changed", WithPictures({retypedFirst, MakePicture(png, L"Front Cover", L"")}));
    lab.Put("pictures removed", WithPictures({}));
    CheckReadPicture(lab, "no picture");

    const struct {
        const char* name;
        Bytes data;
    } sizes[] = {{"smallest JPEG", {0xFF, 0xD8, 0xFF}},
                 {"smallest PNG", PngImage(1, 1)},
                 {"65 KB JPEG", JpegImage(65 * 1024, 2)},
                 {"70 KB PNG", PngImage(70 * 1024, 3)},
                 {"1 MB JPEG", JpegImage(1u << 20, 4)},
                 {"3 MB PNG", PngImage(3u << 20, 5)}};
    for (const auto& item : sizes) {
        lab.Put(item.name, WithPictures({MakePicture(item.data)}, FromUtf8(item.name)));
        tags::Picture back;
        tags::ReadPicture(lab.File(), back);
        lab.Expect(back.data == item.data, std::string(item.name) + ": ReadPicture returns other bytes");
    }
    lab.Put("pictures removed again", WithPictures({}));
    lab.Put("everything removed", MakeInfo({}));
    CheckReadPicture(lab, "everything removed");
    const tags::Info empty = lab.Reading("everything removed");
    lab.Expect(empty.fields.empty() && empty.pictures.empty(), "everything removed leaves " + std::to_string(empty.fields.size()) + " fields and " + std::to_string(empty.pictures.size()) + " pictures");
}

void CheckRemoval(Lab& lab) {
    const Caps& caps = lab.S().caps;
    lab.Reset();
    tags::Info all = StandardInfo();
    for (const auto& f : CustomInfo(caps).fields) {
        if (!tags::IsStandardField(f.name)) all.fields.push_back(f);
    }
    lab.Put("full set", all);
    for (const std::wstring name : {L"TITLE", L"ARTIST", L"ALBUM", L"TRACKNUMBER", L"DATE", L"GENRE", L"COMMENT", L"LYRICS", L"BPM", L"MY CUSTOM FIELD", L"REPLAYGAIN_TRACK_GAIN"}) {
        tags::Info less = all;
        less.fields.erase(std::remove_if(less.fields.begin(), less.fields.end(), [&](const tags::Field& f) { return tags::NormalizeFieldName(f.name) == name; }), less.fields.end());
        lab.Put("without " + Utf8(name), less);
        all = less;
    }
    // A field emptied by the caller is removed as well.
    tags::Info emptied = all;
    for (auto& f : emptied.fields) {
        if (f.name == L"COMPOSER") f.values = {L""};
    }
    lab.Put("a field whose values are empty", emptied);
    lab.Put("only one field left", MakeInfo({MakeField(L"TITLE", {L"Last"})}));
    lab.Put("no field", MakeInfo({}));
    const tags::Info after = lab.Reading("no field");
    lab.Expect(after.fields.empty() && after.pictures.empty(), "a request without content leaves " + std::to_string(after.fields.size()) + " fields");
}

void CheckGrowAndShrink(Lab& lab) {
    const Caps& caps = lab.S().caps;
    lab.Reset();
    const size_t sizes[] = {1000, 200000, 3, 50000, 600000, 10, 1000000, 5000, 70000, 20, 400000, 1};
    std::uint32_t seed = 1;
    for (const size_t size : sizes) {
        tags::Info info = MakeInfo({MakeField(L"TITLE", {L"Size " + std::to_wstring(size)}), MakeField(L"LYRICS", {TextOf(size, seed)}), MakeField(L"COMMENT", {TextOf(size / 3 + 1, seed + 100)}),
                                    MakeField(L"MY NOTES", {TextOf(size / 7 + 1, seed + 200)})});
        if (seed % 3 == 1) info.pictures.push_back(MakePicture(JpegImage(size / 2 + 100, seed), L"Front Cover", L"grow"));
        Names rejected;
        if (caps.joinsSingle && size / 3 + 1 > 32766) rejected.push_back(L"COMMENT");
        lab.Put("tag of " + std::to_string(size) + " characters", info, rejected);
        ++seed;
    }
}

// Attributes, creation time and alternate data streams of the file are those of the original after a Write.
void CheckFileProperties(Lab& lab) {
    lab.Reset();
    const std::wstring full = Long(lab.File());
    const std::wstring stream = full + L":Zone.Identifier";
    const std::string zone = "[ZoneTransfer]\r\nZoneId=3\r\n";
    HANDLE h = CreateFileW(stream.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool hasStream = h != INVALID_HANDLE_VALUE;
    if (hasStream) {
        DWORD n = 0;
        WriteFile(h, zone.data(), static_cast<DWORD>(zone.size()), &n, nullptr);
        CloseHandle(h);
    }
    Times old;
    GetTimes(lab.File(), old);
    ULARGE_INTEGER t{};
    t.QuadPart = 126000000000000000ull; // 2001
    old.created.dwLowDateTime = t.LowPart;
    old.created.dwHighDateTime = t.HighPart;
    t.QuadPart = 127000000000000000ull; // 2003
    old.written.dwLowDateTime = t.LowPart;
    old.written.dwHighDateTime = t.HighPart;
    lab.Expect(SetTimes(lab.File(), old), "timestamps can be set");
    SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED);
    const DWORD before = Attributes(lab.File());
    lab.Put("a file with attributes", MakeInfo({MakeField(L"TITLE", {L"Attributes"})}));
    const DWORD after = Attributes(lab.File());
    lab.Expect(after != INVALID_FILE_ATTRIBUTES && (after & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED)) ==
                                                       (before & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED)),
               "the attributes changed from " + std::to_string(before) + " to " + std::to_string(after));
    Times now;
    GetTimes(lab.File(), now);
    lab.Expect(now.created.dwLowDateTime == old.created.dwLowDateTime && now.created.dwHighDateTime == old.created.dwHighDateTime, "the creation time changed");
    lab.Expect(CompareFileTime(&now.written, &old.written) > 0, "the modification time did not move forward");
    if (hasStream) {
        HANDLE r = CreateFileW(stream.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        std::string back(64, '\0');
        DWORD n = 0;
        if (r != INVALID_HANDLE_VALUE) {
            ReadFile(r, back.data(), static_cast<DWORD>(back.size()), &n, nullptr);
            CloseHandle(r);
        }
        back.resize(n);
        lab.Expect(back == zone, "the alternate data stream (Zone.Identifier) was lost");
    }
    SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
}

// What each format does with the standard fields and with odd names: `TagsTest --map` prints it (not part of CTest).
void MapReport(const Sandbox& box) {
    const std::vector<Sample> samples = AllSamples();
    const Names odd = {L"A", L"AB", L"1ST", L"-X", L"_X", L"(X)", L"X Y", L"X.Y", L"X:Y", L"X/Y", L"X\\Y", L"X;Y", L"X,Y", L"X[Y]", L"X'Y", L"X\"Y", L"X@Y", L"X#Y",
                       L"X&Y", L"X*Y", L"X?Y", L"X!Y", L"X<Y>", L"X|Y", L"X`Y", L"X^Y", L"X$Y", L"X%Y", L"X+Y", L"{X}", L"COVER ART (FRONT)", L"METADATA_BLOCK_PICTURE",
                       L"COVERART", L"APIC", L"TXXX", L"PRIV", L"ALBUM ARTIST", L"YEAR", L"TRACK", L"ENCODER", L"WM/Title", L"TITLE2", L"ID3", L"TAG", L"OggS"};
    for (const Sample& s : samples) {
        Lab lab(s, box.Folder(FromUtf8(s.name)));
        lab.Reset();
        const tags::WriteResult r = tags::Write(lab.File(), StandardInfo());
        std::string line = s.name + ": standard " + Describe(r);
        const tags::Info got = lab.Reading("map");
        const tags::Info want = StandardInfo();
        std::string lossy;
        for (const auto& f : want.fields) {
            const tags::Field* g = FindField(got, f.name);
            if (g != nullptr && g->values != f.values) lossy += " " + Utf8(f.name) + "=[" + Brief(Joined(g->values)) + "]";
        }
        Say(stdout, "", line + (lossy.empty() ? "" : "\n    changed:" + lossy));
        std::string refused;
        for (const auto& name : odd) {
            lab.Reset();
            const tags::WriteResult w = tags::Write(lab.File(), MakeInfo({MakeField(L"TITLE", {L"t"}), MakeField(name, {L"value"})}));
            const tags::Info back = lab.Reading("map name");
            const tags::Field* f = FindField(back, tags::NormalizeFieldName(name));
            std::string others;
            for (const auto& g : back.fields) {
                if (g.name != L"TITLE" && g.name != tags::NormalizeFieldName(name)) others += (others.empty() ? "" : ",") + Utf8(g.name);
            }
            if (w.status != tags::Status::Ok) refused += " [" + Utf8(name) + ": " + StatusName(w.status) + "]";
            else if (f == nullptr || f->values != Names({L"value"})) refused += " [" + Utf8(name) + (w.rejected.empty() ? "" : " rejected") + (others.empty() ? "" : " -> " + others) + (w.detail.empty() ? "" : " (" + Utf8(w.detail) + ")") + "]";
        }
        Say(stdout, "", "    refused names:" + refused);
    }
}

// Dates, numbers and counters are free text for most formats (the editor never validates them); a Vorbis comment created
// by the save must keep the ones that are not numbers. The numeric atoms of MP4 keep the old value of what they cannot hold.
void CheckOddNumbers(Lab& lab) {
    const Caps& caps = lab.S().caps;
    lab.Reset();
    const struct {
        const wchar_t* date;
        const wchar_t* track;
        const wchar_t* disc;
        const wchar_t* bpm;
        Names numericRejects;
    } rounds[] = {{L"Spring 2024", L"A1", L"B", L"fast", {L"TRACKNUMBER", L"DISCNUMBER", L"BPM"}},
                  {L"unknown", L"0", L"0", L"0", {}},
                  {L"2024", L"7", L"1/2", L"128", {}},
                  {L"n/a", L"-1", L"x/y", L"12.5", {L"DISCNUMBER", L"BPM"}}};
    for (const auto& r : rounds) {
        lab.Put(std::string("odd numbers ") + Utf8(r.date),
                MakeInfo({MakeField(L"TITLE", {L"Odd"}), MakeField(L"DATE", {r.date}), MakeField(L"TRACKNUMBER", {r.track}), MakeField(L"DISCNUMBER", {r.disc}),
                          MakeField(L"BPM", {r.bpm}), MakeField(L"MY NUMBER", {r.track})}),
                caps.numeric ? r.numericRejects : Names());
    }
}

// Names and pictures that the format cannot hold are named in `rejected` and the rest is saved.
void CheckRejections(Lab& lab) {
    const Caps& caps = lab.S().caps;
    lab.Reset();
    const Bytes jpeg = JpegImage(2000, 41);
    const Bytes png = PngImage(1500, 42);
    {
        tags::Info info = MakeInfo({MakeField(L"TITLE", {L"Rejections"}), MakeField(L"KEEP ME", {L"kept"})});
        Names rejected;
        if (!caps.colon) {
            info.fields.push_back(MakeField(L"Colon:Name", {L"x"}));
            rejected.push_back(L"COLON:NAME");
        }
        lab.Put("a name the format cannot hold", info, rejected);
    }
    if (caps.maxPictures < tags::kMaxPictures) {
        std::vector<tags::Picture> list;
        for (size_t i = 0; i < caps.maxPictures + 2; ++i) list.push_back(MakePicture(i % 2 == 0 ? jpeg : png, i == 0 ? L"Front Cover" : L"Back Cover", L"p" + std::to_wstring(i)));
        Names rejected;
        for (size_t i = caps.maxPictures; i < list.size(); ++i) rejected.push_back(L"PICTURE " + std::to_wstring(i + 1));
        const tags::WriteResult r = tags::Write(lab.File(), WithPictures(list));
        lab.Expect(r.status == tags::Status::Ok, "too many pictures for the format: " + Describe(r));
        lab.Expect(r.rejected.size() == rejected.size() && Sorted(r.rejected) == Sorted(rejected), "too many pictures: rejected is " + Describe(r) + ", expected " + std::to_string(rejected.size()) + " names");
        const tags::Info got = lab.Reading("too many pictures");
        lab.Expect(got.pictures.size() == caps.maxPictures, "too many pictures: " + std::to_string(got.pictures.size()) + " are stored");
        lab.Sound("too many pictures");
        lab.NoLeftovers("too many pictures");
    }
    if (!caps.webp) {
        const tags::WriteResult r = tags::Write(lab.File(), WithPictures({MakePicture(jpeg), MakePicture(WebpImage(5), L"Back Cover")}));
        lab.Expect(r.status == tags::Status::Ok && r.rejected == Names({L"PICTURE 2"}), "a WebP picture for a format that cannot hold it: " + Describe(r));
        const tags::Info got = lab.Reading("webp");
        lab.Expect(got.pictures.size() == 1 && got.pictures[0].data == jpeg, "the rest of the pictures is saved next to a rejected WebP");
        lab.Sound("webp");
    }
}

// Invalid pictures: the whole Write is refused and the file stays as it was.
void CheckBadPictures(Lab& lab) {
    lab.Reset();
    lab.Put("before the bad pictures", MakeInfo({MakeField(L"TITLE", {L"Intact"})}, {MakePicture(JpegImage(1500, 51))}));
    const Bytes before = Slurp(lab.File());
    Times t0;
    GetTimes(lab.File(), t0);
    const std::vector<Bytes> bad = {{}, {0}, {0xFF}, {0xFF, 0xD8}, {0x89, 'P', 'N', 'G'}, Noise(100, 3), Str("GIF89a"), Str("BM"), Str("RIFF"), Str("<html></html>"), Bytes(40, 0)};
    for (size_t i = 0; i < bad.size(); ++i) {
        tags::Info info = MakeInfo({MakeField(L"TITLE", {L"Changed"})}, {MakePicture(JpegImage(900, 52)), MakePicture(bad[i], L"Back Cover")});
        const tags::WriteResult r = tags::Write(lab.File(), info);
        const std::string label = "bad picture #" + std::to_string(i) + " (" + std::to_string(bad[i].size()) + " bytes)";
        lab.Expect(r.status == tags::Status::Unsupported, label + " answers " + Describe(r));
        lab.Expect(Slurp(lab.File()) == before, label + " changed the file");
        lab.NoLeftovers(label);
    }
    Times t1;
    GetTimes(lab.File(), t1);
    lab.Expect(SameTimes(t0, t1), "bad pictures touched the file");
}

// The same request on two copies of the file gives the same bytes (no clock, no random identifier in the tags).
void CheckDeterminism(Lab& lab, const Path& dir) {
    lab.Reset();
    const Path one = dir / L"copy one";
    const Path two = dir / L"copy two";
    std::error_code ec;
    std::filesystem::create_directories(one, ec);
    std::filesystem::create_directories(two, ec);
    const Path a = one / lab.File().filename();
    const Path b = two / lab.File().filename();
    lab.Expect(WriteAll(a, lab.S().bytes) && WriteAll(b, lab.S().bytes), "copies are written");
    tags::Info info = StandardInfo();
    info.fields.push_back(MakeField(L"MY FIELD", {L"one", L"two"}));
    info.pictures = PictureSet(lab.S().caps);
    const tags::WriteResult ra = tags::Write(a, info);
    const tags::WriteResult rb = tags::Write(b, info);
    lab.Expect(ra.status == tags::Status::Ok && rb.status == tags::Status::Ok, "the copies are written: " + Describe(ra) + " / " + Describe(rb));
    lab.Expect(Slurp(a) == Slurp(b), "the same request on two copies gives different bytes");
    std::filesystem::remove_all(one, ec);
    std::filesystem::remove_all(two, ec);
}

// Errors and safety --------------------------------------------------------------------------------------------------------

const Sample& SampleNamed(const std::vector<Sample>& samples, std::string_view name) {
    const auto it = std::find_if(samples.begin(), samples.end(), [&](const Sample& s) { return s.name == name; });
    Check(it != samples.end(), "the sample " + std::string(name) + " exists");
    return it != samples.end() ? *it : samples.front();
}

void ExpectStatus(tags::Status got, tags::Status want, const std::string& what) {
    Check(got == want, what + ": " + StatusName(got) + ", expected " + StatusName(want));
}

bool Unreadable(tags::Status status) { return status == tags::Status::Unreadable || status == tags::Status::Unsupported; }

// A file that must come out of every failed call exactly as it went in.
class Subject {
public:
    Subject(const Path& dir, const std::wstring& name, Bytes bytes) : dir_(dir), path_(dir / name), bytes_(std::move(bytes)) {
        SetFileAttributesW(Long(path_).c_str(), FILE_ATTRIBUTE_NORMAL);
        Check(WriteAll(path_, bytes_), "the subject " + Utf8(name) + " is written");
    }
    const Path& File() const { return path_; }
    const Bytes& Original() const { return bytes_; }
    void Remember() { bytes_ = Slurp(path_); }
    void Untouched(const std::string& label) const {
        Check(Slurp(path_) == bytes_, label + ": the file changed");
        const Names left = Leftovers(dir_);
        Check(left.empty(), label + ": a temporary file is left: " + (left.empty() ? "" : Utf8(left.front())));
    }

private:
    Path dir_;
    Path path_;
    Bytes bytes_;
};

tags::Info TitleOnly(const std::wstring& title) { return MakeInfo({MakeField(L"TITLE", {title})}); }

void TestMissing(const Path& dir) {
    const Path missing = dir / L"nothing here.mp3";
    tags::Info info;
    info.format = L"stale";
    info.fields.push_back(MakeField(L"TITLE", {L"stale"}));
    std::wstring detail;
    ExpectStatus(tags::Read(missing, info, {}, &detail), tags::Status::NotFound, "Read of a missing file");
    Check(info.format.empty() && info.fields.empty() && info.pictures.empty(), "Read of a missing file leaves the output empty");
    Check(!detail.empty(), "Read of a missing file explains itself");
    tags::Picture picture;
    picture.data = {1, 2, 3};
    ExpectStatus(tags::ReadPicture(missing, picture), tags::Status::NotFound, "ReadPicture of a missing file");
    Check(picture.data.empty(), "ReadPicture of a missing file leaves the picture empty");
    const tags::WriteResult written = tags::Write(missing, TitleOnly(L"x"));
    ExpectStatus(written.status, tags::Status::NotFound, "Write to a missing file");
    Check(!std::filesystem::exists(missing) && NamesIn(dir).empty(), "Write to a missing file creates nothing");
    ExpectStatus(tags::Read(dir / L"no such folder" / L"a.mp3", info), tags::Status::NotFound, "Read in a missing folder");
    ExpectStatus(tags::Write(dir / L"no such folder" / L"a.mp3", TitleOnly(L"x")).status, tags::Status::NotFound, "Write in a missing folder");
    ExpectStatus(tags::Read(Path(), info), tags::Status::NotFound, "Read of an empty path");
    ExpectStatus(tags::Write(Path(), TitleOnly(L"x")).status, tags::Status::NotFound, "Write to an empty path");
    ExpectStatus(tags::Read(Path(L"C:\\a|b?.mp3"), info), tags::Status::NotFound, "Read of a path with invalid characters");
    ExpectStatus(tags::Read(Path(L"Z:\\definitely\\not\\here.flac"), info), tags::Status::NotFound, "Read on a missing drive");

    const Path folder = dir / L"folder.mp3";
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    ExpectStatus(tags::Read(folder, info), tags::Status::NotFound, "Read of a folder");
    ExpectStatus(tags::ReadPicture(folder, picture), tags::Status::NotFound, "ReadPicture of a folder");
    ExpectStatus(tags::Write(folder, TitleOnly(L"x")).status, tags::Status::NotFound, "Write to a folder");
    ExpectStatus(tags::Read(dir, info), tags::Status::NotFound, "Read of the folder itself");
    Check(NamesIn(folder).empty() && Leftovers(dir).empty(), "a folder is left alone");
}

// Whatever the container, a file without valid content is refused without a trace.
void TestHostileFiles(const Path& dir) {
    const std::vector<std::wstring> extensions = {L"mp3", L"mp2", L"aac", L"flac", L"ogg",  L"oga", L"opus", L"spx", L"m4a", L"m4b", L"mp4", L"wma", L"wmv", L"asf",
                                                  L"wav", L"aif", L"aiff", L"aifc", L"ape", L"wv",  L"mpc",  L"tta", L"dsf", L"dff", L"mka", L"mkv", L"webm"};
    const struct {
        const char* what;
        Bytes bytes;
    } contents[] = {{"empty", {}}, {"one byte", {0x41}}, {"text", Str("This is not a media file, whatever its name says.\r\n")}, {"noise", Noise(4000, 77)}, {"zeros", Bytes(5000, 0)}};
    for (const auto& ext : extensions) {
        for (const auto& c : contents) {
            const std::string label = Utf8(ext) + " with " + c.what;
            Subject subject(dir, L"hostile." + ext, c.bytes);
            tags::Info info;
            const tags::Status read = tags::Read(subject.File(), info);
            Check(Unreadable(read), label + ": Read answers " + StatusName(read));
            Check(info.fields.empty() && info.pictures.empty(), label + ": Read returns content");
            tags::Picture picture;
            Check(Unreadable(tags::ReadPicture(subject.File(), picture)), label + ": ReadPicture does not refuse");
            const tags::WriteResult written = tags::Write(subject.File(), MakeInfo({MakeField(L"TITLE", {L"x"})}, {MakePicture(JpegImage(500, 1))}));
            Check(Unreadable(written.status), label + ": Write answers " + Describe(written));
            subject.Untouched(label);
        }
    }
    const tags::Info none;
    Subject empty(dir, L"empty.mp3", {});
    const tags::WriteResult same = tags::Write(empty.File(), none);
    Check(Unreadable(same.status), "an empty request on an empty file: " + Describe(same));
    empty.Untouched("empty file");
}

void TestExtensions(const Path& dir, const std::vector<Sample>& samples) {
    for (const wchar_t* name : {L"a.mp3", L"a.MP3", L"a.Flac", L"a.OGG", L"a.opus", L"a.m4a", L"a.m4b", L"a.mp4", L"a.wma", L"a.wav", L"a.aiff", L"a.ape", L"a.wv", L"a.mpc",
                                L"a.tta", L"a.dsf", L"a.dff", L"a.mka", L"a.mkv", L"a.webm", L"a.spx", L"a.oga", L"a.aac"}) {
        Check(tags::Supports(Path(name)), std::string("Supports knows ") + Utf8(name));
    }
    for (const wchar_t* name : {L"a.txt", L"a.jpg", L"a.png", L"a.pdf", L"a.exe", L"a.dll", L"a", L"a.", L"a.mp3.bak", L"a.mp"}) {
        Check(!tags::Supports(Path(name)), std::string("Supports refuses ") + Utf8(name));
    }
    Check(!tags::Supports(Path()), "Supports refuses an empty path");

    const Sample& plainMp3 = SampleNamed(samples, "mp3-none");
    const Sample& flac = SampleNamed(samples, "flac-rich");
    Subject text(dir, L"notes.txt", plainMp3.bytes);
    tags::Info info;
    ExpectStatus(tags::Read(text.File(), info), tags::Status::Unsupported, "frames without a signature in a .txt file");
    ExpectStatus(tags::Write(text.File(), TitleOnly(L"x")).status, tags::Status::Unsupported, "Write to a .txt file");
    text.Untouched("a .txt file");
    Subject picture(dir, L"cover.jpg", JpegImage(2000, 3));
    ExpectStatus(tags::Read(picture.File(), info), tags::Status::Unsupported, "Read of a JPEG picture");
    picture.Untouched("a JPEG picture");
    Subject nameless(dir, L"readme", Str("plain text"));
    ExpectStatus(tags::Read(nameless.File(), info), tags::Status::Unsupported, "Read of a file without extension");
    // The content decides when it has a signature.
    for (const wchar_t* name : {L"renamed.dat", L"renamed.mp3", L"renamed.m4a", L"renamed"}) {
        Subject renamed(dir, name, flac.bytes);
        const tags::Status status = tags::Read(renamed.File(), info);
        Check(status == tags::Status::Ok && info.format == L"FLAC", std::string("FLAC content named ") + Utf8(name) + ": " + StatusName(status) + " " + Utf8(info.format));
        const tags::WriteResult written = tags::Write(renamed.File(), TitleOnly(L"Renamed"));
        Check(written.status == tags::Status::Ok, std::string("Write to FLAC content named ") + Utf8(name) + ": " + Describe(written));
        const std::string sound = flac.verify(Slurp(renamed.File()));
        Check(sound.empty(), std::string("FLAC content named ") + Utf8(name) + " is damaged: " + sound);
    }
}

void TestReadOnlyAttribute(const Path& dir, const std::vector<Sample>& samples) {
    for (const char* name : {"mp3-v24", "flac-rich", "mp4-moov-last", "ogg-opus", "wav-id3", "asf-tagged"}) {
        const Sample& s = SampleNamed(samples, name);
        Subject subject(dir, FromUtf8(s.name) + L"." + s.ext, s.bytes);
        const std::wstring full = Long(subject.File());
        tags::Info info;
        Check(tags::Read(subject.File(), info) == tags::Status::Ok && !info.readOnly, std::string(name) + ": a normal file is not read-only");
        Check(SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_ARCHIVE) != FALSE, std::string(name) + ": the attribute is set");
        info = tags::Info{};
        Check(tags::Read(subject.File(), info) == tags::Status::Ok && info.readOnly, std::string(name) + ": Read reports the read-only attribute");
        const tags::Info same = info;
        const tags::WriteResult noop = tags::Write(subject.File(), same);
        Check(noop.status == tags::Status::Ok, std::string(name) + ": writing nothing to a read-only file answers " + Describe(noop));
        const tags::WriteResult refused = tags::Write(subject.File(), TitleOnly(L"Read only"));
        ExpectStatus(refused.status, tags::Status::ReadOnly, std::string(name) + ": Write to a read-only file");
        Check((Attributes(subject.File()) & FILE_ATTRIBUTE_READONLY) != 0, std::string(name) + ": the attribute is kept");
        subject.Untouched(std::string(name) + " read-only");
        SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
        const tags::WriteResult now = tags::Write(subject.File(), TitleOnly(L"Writable again"));
        Check(now.status == tags::Status::Ok, std::string(name) + ": Write after clearing the attribute answers " + Describe(now));
        Check(s.verify(Slurp(subject.File())).empty(), std::string(name) + ": damaged after clearing the attribute");
    }
}

// Another program holds the file. Without sharing of deletion the replacement is impossible: InUse, nothing changed.
// A holder that shares deletion (most players) does not prevent it, and keeps reading the old content.
void TestSharing(const Path& dir, const std::vector<Sample>& samples) {
    for (const char* name : {"mp3-v23", "flac-plain", "mp4-moov-first", "wav-plain", "asf-plain"}) {
        const Sample& s = SampleNamed(samples, name);
        const std::string n = name;
        Subject subject(dir, FromUtf8(s.name) + L"." + s.ext, s.bytes);
        const std::wstring full = Long(subject.File());
        const auto hold = [&](DWORD access, DWORD share) { return CreateFileW(full.c_str(), access, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr); };
        tags::Info info;

        HANDLE exclusive = hold(GENERIC_READ | GENERIC_WRITE, 0);
        Check(exclusive != INVALID_HANDLE_VALUE, n + ": the exclusive handle is opened");
        if (exclusive != INVALID_HANDLE_VALUE) {
            ExpectStatus(tags::Read(subject.File(), info), tags::Status::InUse, n + ": Read of an exclusively held file");
            tags::Picture held;
            ExpectStatus(tags::ReadPicture(subject.File(), held), tags::Status::InUse, n + ": ReadPicture of an exclusively held file");
            ExpectStatus(tags::Write(subject.File(), TitleOnly(L"Held")).status, tags::Status::InUse, n + ": Write to an exclusively held file");
            CloseHandle(exclusive);
        }
        subject.Untouched(n + " held exclusively");

        HANDLE reader = hold(GENERIC_READ, FILE_SHARE_READ);
        Check(reader != INVALID_HANDLE_VALUE, n + ": the reading handle is opened");
        if (reader != INVALID_HANDLE_VALUE) {
            Check(tags::Read(subject.File(), info) == tags::Status::Ok, n + ": Read works while a reader holds the file");
            const auto began = Clock::now();
            const tags::WriteResult held = tags::Write(subject.File(), TitleOnly(L"Held"));
            ExpectStatus(held.status, tags::Status::InUse, n + ": Write while a reader refuses the deletion");
            Check(Clock::now() - began < std::chrono::seconds(5), n + ": the refusal takes too long");
            subject.Untouched(n + " held by a reader");
            CloseHandle(reader);
        }
        HANDLE writer = hold(GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE);
        if (writer != INVALID_HANDLE_VALUE) {
            ExpectStatus(tags::Write(subject.File(), TitleOnly(L"Held")).status, tags::Status::InUse, n + ": Write while a writer refuses the deletion");
            subject.Untouched(n + " held by a writer");
            CloseHandle(writer);
        }

        HANDLE player = hold(GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE);
        Check(player != INVALID_HANDLE_VALUE, n + ": the playing handle is opened");
        if (player != INVALID_HANDLE_VALUE) {
            const tags::WriteResult played = tags::Write(subject.File(), TitleOnly(L"While playing"));
            Check(played.status == tags::Status::Ok, n + ": Write while a player shares deletion answers " + Describe(played));
            Bytes old(s.bytes.size() + 16);
            DWORD got = 0;
            SetFilePointer(player, 0, nullptr, FILE_BEGIN);
            ReadFile(player, old.data(), static_cast<DWORD>(old.size()), &got, nullptr);
            old.resize(got);
            Check(old == s.bytes, n + ": the player's handle no longer sees the content it opened");
            tags::Info now;
            Check(tags::Read(subject.File(), now) == tags::Status::Ok && FindField(now, L"TITLE") != nullptr && FindField(now, L"TITLE")->values == Names({L"While playing"}),
                  n + ": the path shows the new tags");
            Check(s.verify(Slurp(subject.File())).empty(), n + ": damaged while playing");
            CloseHandle(player);
        }
        const Names left = Leftovers(subject.File().parent_path());
        Check(left.empty(), n + ": a temporary file is left after the sharing tests: " + (left.empty() ? "" : Utf8(left.front())));
    }
}

// Writers and a reader on the same file: every Write is all or nothing, the reader never sees a torn file.
void TestConcurrentWriters(const Path& dir, const std::vector<Sample>& samples) {
    for (const char* name : {"mp3-v24", "flac-rich", "mp4-moov-first"}) {
        const Sample& s = SampleNamed(samples, name);
        const std::string n = name;
        Subject subject(dir, L"concurrent-" + FromUtf8(s.name) + L"." + s.ext, s.bytes);
        std::mutex lock;
        std::map<tags::Status, int> writes;
        std::map<tags::Status, int> reads;
        std::atomic<bool> done{false};
        std::vector<std::thread> writers;
        for (int w = 0; w < 4; ++w) {
            writers.emplace_back([&, w] {
                for (int i = 0; i < 8; ++i) {
                    const tags::WriteResult r = tags::Write(subject.File(), TitleOnly(L"Writer " + std::to_wstring(w) + L" round " + std::to_wstring(i) + L" " + kAccents));
                    std::lock_guard<std::mutex> guard(lock);
                    ++writes[r.status];
                }
            });
        }
        std::thread reader([&] {
            while (!done) {
                tags::Info info;
                const tags::Status status = tags::Read(subject.File(), info);
                std::lock_guard<std::mutex> guard(lock);
                ++reads[status];
            }
        });
        for (auto& t : writers) t.join();
        done = true;
        reader.join();
        std::string summary;
        for (const auto& [status, count] : writes) summary += std::string(" ") + StatusName(status) + "=" + std::to_string(count);
        std::string seen;
        for (const auto& [status, count] : reads) seen += std::string(" ") + StatusName(status) + "=" + std::to_string(count);
        Note(n + ": 32 concurrent writes answered" + summary + "; the reader saw" + seen);
        Check(writes[tags::Status::Ok] > 0, n + ": no concurrent Write succeeded");
        for (const auto& [status, count] : writes) {
            Check(status == tags::Status::Ok || status == tags::Status::InUse || status == tags::Status::Failed || status == tags::Status::NotFound,
                  n + ": a concurrent Write answered " + StatusName(status));
        }
        for (const auto& [status, count] : reads) {
            Check(status == tags::Status::Ok || status == tags::Status::InUse || status == tags::Status::NotFound, n + ": a concurrent Read answered " + StatusName(status));
        }
        Check(reads[tags::Status::Ok] > 0, n + ": the reader never succeeded");
        tags::Info info;
        Check(tags::Read(subject.File(), info) == tags::Status::Ok, n + ": the file is unreadable after the concurrent writes");
        const tags::Field* title = FindField(info, L"TITLE");
        Check(title != nullptr && title->values.size() == 1 && title->values.front().rfind(L"Writer ", 0) == 0, n + ": the title is not one a writer wrote");
        const std::string sound = s.verify(Slurp(subject.File()));
        Check(sound.empty(), n + ": the file is damaged after the concurrent writes: " + sound);
        const Names left = Leftovers(dir);
        Check(left.empty(), n + ": a temporary file is left after the concurrent writes: " + (left.empty() ? "" : Utf8(left.front())));
    }
}

// Denies the creation of files in a folder for the current user, until released.
class FolderLock {
public:
    explicit FolderLock(const Path& folder) : path_(Extended(folder)) {
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        PACL current = nullptr;
        error_ = GetNamedSecurityInfoW(path_.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &current, nullptr, &descriptor);
        if (error_ != ERROR_SUCCESS) return;
        descriptor_ = descriptor;
        current_ = current;
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            error_ = GetLastError();
            return;
        }
        DWORD needed = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
        std::vector<BYTE> user(needed);
        const bool got = needed != 0 && GetTokenInformation(token, TokenUser, user.data(), needed, &needed);
        CloseHandle(token);
        if (!got) {
            error_ = GetLastError();
            return;
        }
        EXPLICIT_ACCESS_W deny{};
        deny.grfAccessPermissions = FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY;
        deny.grfAccessMode = DENY_ACCESS;
        deny.grfInheritance = NO_INHERITANCE;
        deny.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        deny.Trustee.TrusteeType = TRUSTEE_IS_USER;
        deny.Trustee.ptstrName = reinterpret_cast<LPWSTR>(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid);
        PACL updated = nullptr;
        error_ = SetEntriesInAclW(1, &deny, current_, &updated);
        if (error_ != ERROR_SUCCESS) return;
        error_ = SetNamedSecurityInfoW(path_.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, updated, nullptr);
        LocalFree(updated);
        locked_ = error_ == ERROR_SUCCESS;
    }
    ~FolderLock() {
        Release();
        if (descriptor_ != nullptr) LocalFree(descriptor_);
    }
    FolderLock(const FolderLock&) = delete;
    FolderLock& operator=(const FolderLock&) = delete;
    bool Active() const { return locked_; }
    DWORD Error() const { return error_; }
    void Release() {
        if (locked_) {
            SetNamedSecurityInfoW(path_.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, current_, nullptr);
            locked_ = false;
        }
    }

private:
    std::wstring path_;
    PSECURITY_DESCRIPTOR descriptor_ = nullptr;
    PACL current_ = nullptr;
    DWORD error_ = ERROR_SUCCESS;
    bool locked_ = false;
};

// The file can be written but no file can be created next to it: the engine does not fall back on editing it in place.
void TestReadOnlyFolder(const Path& dir, const std::vector<Sample>& samples) {
    for (const char* name : {"mp3-v24", "flac-rich", "mp4-moov-first", "wav-id3"}) {
        const Sample& s = SampleNamed(samples, name);
        const std::string n = name;
        const Path folder = dir / (L"locked " + FromUtf8(s.name));
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        Subject subject(folder, FromUtf8(s.name) + L"." + s.ext, s.bytes);
        FolderLock lock(folder);
        if (!lock.Active()) {
            Skip(n + ": the folder cannot be made read-only for this user (error " + std::to_string(lock.Error()) + ")");
            continue;
        }
        if (WriteAll(folder / L"probe.tmp", {1})) {
            Skip(n + ": the folder still accepts new files");
            lock.Release();
            continue;
        }
        tags::Info info;
        Check(tags::Read(subject.File(), info) == tags::Status::Ok, n + ": Read works in a folder that refuses new files");
        const tags::Info same = info;
        const tags::WriteResult noop = tags::Write(subject.File(), same);
        Check(noop.status == tags::Status::Ok, n + ": writing nothing in a locked folder answers " + Describe(noop));
        const tags::WriteResult refused = tags::Write(subject.File(), TitleOnly(L"Locked folder"));
        ExpectStatus(refused.status, tags::Status::ReadOnly, n + ": Write in a folder that refuses new files");
        Check(!refused.detail.empty(), n + ": the refusal is not explained");
        subject.Untouched(n + " in a locked folder");
        lock.Release();
        const tags::WriteResult now = tags::Write(subject.File(), TitleOnly(L"Unlocked folder"));
        Check(now.status == tags::Status::Ok, n + ": Write after unlocking the folder answers " + Describe(now));
        Check(s.verify(Slurp(subject.File())).empty(), n + ": damaged after unlocking the folder");
    }
}

// The same file under every spelling Windows accepts.
std::vector<std::pair<std::string, Path>> Spellings(const Path& file) {
    std::vector<std::pair<std::string, Path>> out;
    const std::wstring plain = file.wstring();
    out.emplace_back("plain", file);
    out.emplace_back("extended prefix", Path(L"\\\\?\\" + plain));
    std::wstring slashes = plain;
    std::replace(slashes.begin(), slashes.end(), L'\\', L'/');
    out.emplace_back("forward slashes", Path(slashes));
    out.emplace_back("dot segments", file.parent_path() / L"nowhere" / L".." / L"." / file.filename());
    std::wstring upper = plain;
    CharUpperW(upper.data());
    out.emplace_back("upper case", Path(upper));
    return out;
}

void WriteThroughSpellings(const Path& file, const Sample& s, const std::string& group, bool allSpellings) {
    int index = 0;
    for (const auto& [label, path] : Spellings(file)) {
        if (!allSpellings && index++ > 1) break;
        const std::string what = group + " (" + label + ")";
        tags::Info info;
        std::wstring detail;
        const tags::Status status = tags::Read(path, info, {}, &detail);
        Check(status == tags::Status::Ok && info.format == s.format, what + ": Read answers " + StatusName(status) + " " + Utf8(detail) + " " + Utf8(info.format));
        const std::wstring title = L"Via " + FromUtf8(label) + L" " + kCjk;
        const tags::WriteResult written = tags::Write(path, TitleOnly(title));
        Check(written.status == tags::Status::Ok, what + ": Write answers " + Describe(written));
        tags::Info back;
        const tags::Status again = tags::Read(file, back);
        const tags::Field* field = FindField(back, L"TITLE");
        Check(again == tags::Status::Ok && field != nullptr && field->values == Names({title}), what + ": the new title is not in the file");
        const std::string sound = s.verify(Slurp(file));
        Check(sound.empty(), what + ": the file is damaged: " + sound);
        const Names left = Leftovers(file.parent_path());
        Check(left.empty(), what + ": a temporary file is left: " + (left.empty() ? "" : Utf8(left.front())));
    }
}

class WorkingFolder {
public:
    explicit WorkingFolder(const Path& folder) {
        wchar_t buffer[2 * MAX_PATH];
        const DWORD n = GetCurrentDirectoryW(static_cast<DWORD>(std::size(buffer)), buffer);
        if (n > 0 && n < std::size(buffer)) previous_.assign(buffer, n);
        ok_ = SetCurrentDirectoryW(folder.c_str()) != FALSE;
    }
    ~WorkingFolder() {
        if (!previous_.empty()) SetCurrentDirectoryW(previous_.c_str());
    }
    WorkingFolder(const WorkingFolder&) = delete;
    WorkingFolder& operator=(const WorkingFolder&) = delete;
    bool Ok() const { return ok_; }

private:
    std::wstring previous_;
    bool ok_ = false;
};

void TestPathSpellings(const Path& dir, const std::vector<Sample>& samples) {
    for (const char* name : {"mp3-v23", "flac-rich", "mp4-moov-first", "ogg-opus", "wav-plain"}) {
        const Sample& s = SampleNamed(samples, name);
        Subject subject(dir, L"spelling " + FromUtf8(s.name) + L"." + s.ext, s.bytes);
        WriteThroughSpellings(subject.File(), s, name, true);

        wchar_t shortName[2 * MAX_PATH];
        const DWORD n = GetShortPathNameW(subject.File().c_str(), shortName, static_cast<DWORD>(std::size(shortName)));
        if (n > 0 && n < std::size(shortName) && std::wstring(shortName) != subject.File().wstring()) {
            tags::Info info;
            const tags::WriteResult written = tags::Write(Path(shortName), TitleOnly(L"Via the short name"));
            Check(written.status == tags::Status::Ok && tags::Read(subject.File(), info) == tags::Status::Ok && FindField(info, L"TITLE") != nullptr &&
                      FindField(info, L"TITLE")->values == Names({L"Via the short name"}),
                  std::string(name) + ": Write through the 8.3 name answers " + Describe(written));
            Check(s.verify(Slurp(subject.File())).empty(), std::string(name) + ": damaged through the 8.3 name");
        } else if (std::string(name) == "mp3-v23") {
            Note("8.3 names are not generated on this volume: that spelling is not tested");
        }

        const Path folder = subject.File().parent_path();
        WorkingFolder here(folder);
        if (!here.Ok()) {
            Skip("the working folder cannot be changed");
            continue;
        }
        for (const Path& relative : {subject.File().filename(), Path(L".") / subject.File().filename(), Path(L"nowhere") / L".." / subject.File().filename()}) {
            tags::Info info;
            const std::wstring title = L"Relative " + relative.wstring();
            const tags::WriteResult written = tags::Write(relative, TitleOnly(title));
            Check(written.status == tags::Status::Ok && tags::Read(relative, info) == tags::Status::Ok && FindField(info, L"TITLE") != nullptr &&
                      FindField(info, L"TITLE")->values == Names({title}),
                  std::string(name) + ": Write through the relative path " + Utf8(relative.wstring()) + " answers " + Describe(written));
            Check(s.verify(Slurp(subject.File())).empty(), std::string(name) + ": damaged through a relative path");
        }
    }
}

void TestUnicodePaths(const Path& dir, const std::vector<Sample>& samples) {
    const std::vector<std::wstring> folders = {
        L"Caf\u00E9 cr\u00E8me \u00C5ngstr\u00F6m",
        L"\u65E5\u672C\u8A9E \u4E2D\u6587 \uD55C\uAD6D\uC5B4",
        L"emoji \U0001F3B5\U0001F389 \U0001D11E",
        L"spaces   inside  [brackets] (parens) #hash & amp %percent '+=,;~!@$^",
        L"\u0645\u0631\u062D\u0628\u0627 \u05E9\u05DC\u05D5\u05DD",
        L"e\u0301 combining a\u0308 \u212B",
    };
    const std::vector<std::wstring> files = {
        L"Track \u2460 \u00E9\u00E8 \U0001F3B6",
        L"\u30BF\u30A4\u30C8\u30EB \u2014 \u6B4C",
        L"  leading spaces and 100% (live) #1",
        L"plain",
    };
    size_t next = 0;
    for (const char* name : {"mp3-v24", "flac-rich", "mp4-moov-first", "ogg-opus"}) {
        const Sample& s = SampleNamed(samples, name);
        for (const std::wstring& folder : folders) {
            const Path where = dir / (L"unicode-" + std::to_wstring(next)) / folder;
            std::error_code ec;
            std::filesystem::create_directories(Long(where), ec);
            Subject subject(where, files[next % files.size()] + L"." + s.ext, s.bytes);
            ++next;
            WriteThroughSpellings(subject.File(), s, std::string(name) + " in " + Utf8(folder), false);
        }
    }
}

// A folder whose absolute path has exactly `chars` characters.
Path FolderOfLength(Path path, size_t chars) {
    size_t level = 0;
    while (path.native().size() < chars) {
        const size_t need = chars - path.native().size();
        if (need < 2) break;
        const size_t length = need <= 101 ? need - 1 : (need == 102 ? 99 : 100);
        path /= std::wstring(length, static_cast<wchar_t>(L'a' + level++ % 26));
    }
    return path;
}

void TestLongPaths(const Path& dir, const std::vector<Sample>& samples) {
    const Sample& mp3 = SampleNamed(samples, "mp3-v24");
    const Sample& flac = SampleNamed(samples, "flac-rich");
    const Sample& mp4 = SampleNamed(samples, "mp4-moov-last");
    // Around the two limits that matter: 260 for the file itself, and for the temporary file next to it.
    for (const size_t folderChars : {size_t(200), size_t(222), size_t(236), size_t(247), size_t(300), size_t(420)}) {
        const Path folder = FolderOfLength(dir / L"deep", folderChars);
        Check(folder.native().size() == folderChars, "the folder of " + std::to_string(folderChars) + " characters is built");
        std::error_code ec;
        std::filesystem::create_directories(Extended(folder), ec);
        for (const size_t nameChars : {size_t(5), size_t(60), size_t(250)}) {
            for (const Sample* s : {&mp3, &flac, &mp4}) {
                if (s == &mp4 && nameChars != 5) continue;
                const std::wstring ext = L"." + s->ext;
                const Path file = folder / (std::wstring(nameChars - ext.size(), L'n') + ext);
                Subject subject(folder, file.filename().wstring(), s->bytes);
                const std::string group = s->name + " at " + std::to_string(file.native().size()) + " characters";
                WriteThroughSpellings(subject.File(), *s, group, folderChars + nameChars < 600);
            }
        }
    }
    // The file path itself on either side of 230 (where the engine switches to the extended form) and of 260.
    const Path folder = FolderOfLength(dir / L"edge", 200);
    std::error_code ec;
    std::filesystem::create_directories(Extended(folder), ec);
    for (const size_t total : {size_t(225), size_t(229), size_t(230), size_t(231), size_t(235), size_t(257), size_t(258), size_t(259), size_t(260), size_t(261), size_t(263)}) {
        const std::wstring ext = L".mp3";
        const Path file = folder / (std::wstring(total - folder.native().size() - 1 - ext.size(), L'e') + ext);
        Subject subject(folder, file.filename().wstring(), mp3.bytes);
        WriteThroughSpellings(subject.File(), mp3, "file path of " + std::to_string(file.native().size()) + " characters", false);
    }
}

void TestLinks(const Path& dir, const std::vector<Sample>& samples) {
    const Sample& s = SampleNamed(samples, "mp3-v23");
    Subject target(dir, L"link target.mp3", s.bytes);
    const Path link = dir / L"symbolic link.mp3";
    std::error_code ec;
    std::filesystem::create_symlink(target.File(), link, ec);
    if (ec) {
        Skip("symbolic links cannot be created here (" + ec.message() + ")");
    } else {
        tags::Info info;
        Check(tags::Read(link, info) == tags::Status::Ok && info.format == s.format, "Read through a symbolic link");
        const tags::WriteResult written = tags::Write(link, TitleOnly(L"Through a symbolic link"));
        Check(written.status == tags::Status::Ok, "Write through a symbolic link answers " + Describe(written));
        Check(std::filesystem::is_symlink(link, ec), "the symbolic link is still a link after Write");
        info = tags::Info{};
        Check(tags::Read(target.File(), info) == tags::Status::Ok && FindField(info, L"TITLE") != nullptr &&
                  FindField(info, L"TITLE")->values == Names({L"Through a symbolic link"}),
              "the target of the symbolic link carries the new title");
        Check(s.verify(Slurp(target.File())).empty(), "the target of the symbolic link is damaged");
        Check(Leftovers(dir).empty(), "a temporary file is left next to the symbolic link");
    }
    const Path hard = dir / L"hard link.mp3";
    if (CreateHardLinkW(Long(hard).c_str(), Long(target.File()).c_str(), nullptr)) {
        const tags::WriteResult written = tags::Write(hard, TitleOnly(L"Through a hard link"));
        Check(written.status == tags::Status::Ok, "Write through a hard link answers " + Describe(written));
        tags::Info a;
        tags::Info b;
        const bool readA = tags::Read(hard, a) == tags::Status::Ok;
        const bool readB = tags::Read(target.File(), b) == tags::Status::Ok;
        Check(readA && readB, "both names of a hard link stay readable");
        Check(s.verify(Slurp(hard)).empty() && s.verify(Slurp(target.File())).empty(), "a name of the hard link is damaged");
        Note("a Write through one of two hard links replaces that name only: the other keeps its old content");
    } else {
        Skip("hard links cannot be created here (error " + std::to_string(GetLastError()) + ")");
    }
}

// A UNC path: the engine must not assume a local volume.
void TestNetworkPath(const Path& dir, const std::vector<Sample>& samples) {
    const std::wstring local = dir.wstring();
    if (local.size() < 4 || local[1] != L':' || local[2] != L'\\') {
        Skip("the test folder is not on a drive letter: no network path to try");
        return;
    }
    const std::wstring root = L"\\\\localhost\\" + std::wstring(1, local[0]) + L"$";
    const Path share = Path(root + local.substr(2));
    if (GetFileAttributesW(share.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Skip("the administrative share " + Utf8(root) + " is not reachable (error " + std::to_string(GetLastError()) + "): no network path to try");
        return;
    }
    for (const char* name : {"mp3-v24", "flac-rich", "mp4-moov-last", "wav-id3", "asf-tagged"}) {
        const Sample& s = SampleNamed(samples, name);
        const std::string n = name;
        Subject subject(dir, L"share-" + FromUtf8(s.name) + L"." + s.ext, s.bytes);
        const Path remote = share / subject.File().filename();
        tags::Info info;
        std::wstring detail;
        const tags::Status status = tags::Read(remote, info, {}, &detail);
        Check(status == tags::Status::Ok && info.format == s.format, n + ": Read over the network answers " + StatusName(status) + " " + Utf8(detail));
        const std::wstring title = L"Over the network " + kAccents;
        const tags::WriteResult written = tags::Write(remote, TitleOnly(title));
        Check(written.status == tags::Status::Ok, n + ": Write over the network answers " + Describe(written));
        tags::Info back;
        Check(tags::Read(subject.File(), back) == tags::Status::Ok && FindField(back, L"TITLE") != nullptr && FindField(back, L"TITLE")->values == Names({title}),
              n + ": the title written over the network is not in the file");
        const std::string sound = s.verify(Slurp(subject.File()));
        Check(sound.empty(), n + ": damaged over the network: " + sound);
        const Bytes written1 = Slurp(subject.File());
        const tags::WriteResult again = tags::Write(remote, TitleOnly(title));
        Check(again.status == tags::Status::Ok && Slurp(subject.File()) == written1, n + ": the second Write over the network changed the file");
        const Names left = Leftovers(dir);
        Check(left.empty(), n + ": a temporary file is left over the network: " + (left.empty() ? "" : Utf8(left.front())));
        const tags::WriteResult held = [&] {
            HANDLE h = CreateFileW(Long(subject.File()).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            const tags::WriteResult r = tags::Write(remote, TitleOnly(L"Held over the network"));
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            return r;
        }();
        Check(held.status == tags::Status::InUse || held.status == tags::Status::Failed, n + ": Write over the network to a held file answers " + Describe(held));
        Check(Slurp(subject.File()) == written1 && Leftovers(dir).empty(), n + ": a held file changed over the network");
    }
}

tags::Info ManyFields(size_t count) {
    tags::Info info = TitleOnly(L"Many fields");
    for (size_t i = 1; i < count; ++i) {
        char label[32];
        std::snprintf(label, sizeof(label), "CUSTOM %04zu", i);
        info.fields.push_back(MakeField(FromUtf8(label), {L"value " + std::to_wstring(i)}));
    }
    return info;
}

tags::Info ManyValues(size_t count) {
    Names values;
    for (size_t i = 0; i < count; ++i) values.push_back(L"Artist " + std::to_wstring(i) + L" " + kAccents);
    return MakeInfo({MakeField(L"ARTIST", values), MakeField(L"TITLE", {L"Many values"})});
}

tags::Info ManyPictures(size_t count) {
    static const wchar_t* const types[] = {L"Front Cover", L"Back Cover", L"Artist", L"Media", L"Other", L"Illustration"};
    tags::Info info = TitleOnly(L"Many pictures");
    for (size_t i = 0; i < count; ++i) {
        info.pictures.push_back(MakePicture(i % 2 == 0 ? JpegImage(200 + i, static_cast<std::uint32_t>(i)) : PngImage(300 + i, static_cast<std::uint32_t>(i)), types[i % 6],
                                            L"picture " + std::to_wstring(i)));
    }
    return info;
}

// The limits of the header: one more is TooLarge and leaves the file alone, the limit itself is stored.
void TestLimits(const Path& dir, const std::vector<Sample>& samples) {
    for (const char* name : {"mp3-v24", "flac-rich", "mp4-moov-first", "ogg-opus"}) {
        const Sample& s = SampleNamed(samples, name);
        const std::string n = name;
        Subject subject(dir, L"limits-" + FromUtf8(s.name) + L"." + s.ext, s.bytes);
        const auto refused = [&](const std::string& what, const tags::Info& info) {
            const tags::WriteResult r = tags::Write(subject.File(), info);
            ExpectStatus(r.status, tags::Status::TooLarge, n + ": " + what);
            Check(!r.detail.empty(), n + ": " + what + " is not explained");
            subject.Untouched(n + ": " + what);
        };
        const auto accepted = [&](const std::string& what, const tags::Info& info) {
            const tags::WriteResult r = tags::Write(subject.File(), info);
            Check(r.status == tags::Status::Ok && r.rejected.empty(), n + ": " + what + " answers " + Describe(r));
            const std::string sound = s.verify(Slurp(subject.File()));
            Check(sound.empty(), n + ": " + what + " damages the file: " + sound);
            tags::Info got;
            Check(tags::Read(subject.File(), got) == tags::Status::Ok, n + ": " + what + " cannot be read back");
            const std::string diff = Compare(Expected(info, {}), got, s.caps);
            Check(diff.empty(), n + ": " + what + " is not stored as asked: " + diff);
            Check(Leftovers(subject.File().parent_path()).empty(), n + ": " + what + " leaves a temporary file");
            subject.Remember();
        };
        refused("513 fields", ManyFields(tags::kMaxFields + 1));
        accepted("512 fields", ManyFields(tags::kMaxFields));
        refused("65 values in one field", ManyValues(tags::kMaxValues + 1));
        accepted("64 values in one field", ManyValues(tags::kMaxValues));
        refused("17 pictures", ManyPictures(tags::kMaxPictures + 1));
        accepted("16 pictures", ManyPictures(tags::kMaxPictures));
        refused("a value of kMaxValueChars + 1 characters", MakeInfo({MakeField(L"LYRICS", {std::wstring(tags::kMaxValueChars + 1, L'x')})}));
        accepted("a value of kMaxValueChars characters", MakeInfo({MakeField(L"LYRICS", {std::wstring(tags::kMaxValueChars, L'x')})}));
        refused("a picture description of kMaxValueChars + 1 characters",
                MakeInfo({}, {MakePicture(JpegImage(500, 1), L"Front Cover", std::wstring(tags::kMaxValueChars + 1, L'd'))}));
        refused("a picture of 16 MiB + 1 byte", MakeInfo({}, {MakePicture(JpegImage(tags::kMaxPictureBytes + 1, 2))}));
        // Names that exceed the limit only after normalization are one field, not two.
        accepted("one field under 512 spellings", MakeInfo({MakeField(L"My Field", {L"a"}), MakeField(L"my field", {L"b"}), MakeField(L" MY FIELD ", {L"c"})}));
    }
    // The largest picture: ID3v2 and MP4 take it; a FLAC block stops at 16 MiB - 1, so the format refuses it.
    for (const char* name : {"mp3-v24", "mp4-moov-first", "flac-rich"}) {
        const Sample& s = SampleNamed(samples, name);
        const std::string n = name;
        Subject subject(dir, L"biggest-" + FromUtf8(s.name) + L"." + s.ext, s.bytes);
        const tags::Info big = MakeInfo({MakeField(L"TITLE", {L"Biggest picture"})}, {MakePicture(JpegImage(tags::kMaxPictureBytes, 9))});
        const auto began = Clock::now();
        const tags::WriteResult r = tags::Write(subject.File(), big);
        const double seconds = std::chrono::duration<double>(Clock::now() - began).count();
        Note(n + ": a picture of exactly 16 MiB: " + Describe(r) + " in " + std::to_string(seconds).substr(0, 4) + " s");
        if (r.status == tags::Status::Ok) {
            tags::Info got;
            Check(tags::Read(subject.File(), got) == tags::Status::Ok, n + ": the 16 MiB picture cannot be read back");
            const bool dropped = std::find(r.rejected.begin(), r.rejected.end(), L"PICTURE 1") != r.rejected.end();
            Check(dropped ? got.pictures.empty() : (got.pictures.size() == 1 && got.pictures.front().data == big.pictures.front().data),
                  n + ": the 16 MiB picture is neither stored nor reported");
            Check(s.verify(Slurp(subject.File())).empty(), n + ": the 16 MiB picture damages the file");
        } else {
            Check(r.status == tags::Status::Failed || r.status == tags::Status::TooLarge, n + ": the 16 MiB picture answers " + Describe(r));
            subject.Untouched(n + " after refusing a picture of 16 MiB");
        }
        Check(Leftovers(subject.File().parent_path()).empty(), n + ": a temporary file is left by the 16 MiB picture");
    }
}

// A cover in a format the engine does not know must not stop the editor from saving the fields around it; unknown bytes that
// the file does not hold yet are refused.
void TestUnknownPictures(const Path& dir) {
    const Bytes tiff = Cat({Str("II*"), {0}, {8, 0, 0, 0}, Noise(700, 77)});
    const Bytes frames = Mp3Frames(30, 7);
    const Bytes audio = FlacAudio(20, 9);
    struct Case {
        std::string name;
        std::wstring file;
        Bytes bytes;
        std::function<std::string(const Bytes&)> verify;
    };
    const auto mp3 = [&](int major) {
        return Case{"mp3 v2." + std::to_string(major), L"unknown-" + std::to_wstring(major) + L".mp3",
                    Cat({Id3Tag(major, {Id3Frame(major, "TIT2", Latin1Text("Old")), ApicFrame(major, tiff, "image/tiff", 3)}, 64), frames}),
                    [frames](const Bytes& b) { return Mp3Verify(b, frames, true); }};
    };
    Case flac{"flac", L"unknown.flac",
              Cat({Str("fLaC"), FlacBlock(0, false, FlacStreamInfo()), FlacBlock(4, false, VorbisCommentBody("v", {"TITLE=Old"})), FlacBlock(6, false, FlacPicture(tiff, "image/tiff", 3)),
                   FlacBlock(1, true, Bytes(100, 0)), audio}),
              [audio](const Bytes& b) -> std::string {
                  FlacLayout layout;
                  std::string error;
                  if (!ParseFlac(b, layout, error)) return error;
                  return b.size() - layout.audio == audio.size() && std::memcmp(b.data() + layout.audio, audio.data(), audio.size()) == 0 ? std::string() : "the audio frames changed";
              }};
    for (const Case& c : {mp3(3), mp3(4), flac}) {
        const std::string n = c.name;
        Subject subject(dir, c.file, c.bytes);
        tags::Info info;
        Check(tags::Read(subject.File(), info) == tags::Status::Ok && info.pictures.size() == 1 && info.pictures[0].data == tiff, n + ": the TIFF cover is read");
        if (info.pictures.size() != 1) continue;
        Check(info.pictures[0].mime == L"image/tiff", n + ": the stored mime type of the TIFF cover is [" + Utf8(info.pictures[0].mime) + "]");

        const tags::WriteResult same = tags::Write(subject.File(), info);
        Check(same.status == tags::Status::Ok && same.rejected.empty(), n + ": writing back what was read answers " + Describe(same));
        subject.Untouched(n + " after writing back what was read");

        tags::Info edited = info;
        std::erase_if(edited.fields, [](const tags::Field& f) { return f.name == L"TITLE"; });
        edited.fields.push_back(MakeField(L"TITLE", {L"New " + kAccents}));
        edited.fields.push_back(MakeField(L"Extra Field", {L"extra"}));
        const tags::WriteResult saved = tags::Write(subject.File(), edited);
        Check(saved.status == tags::Status::Ok && saved.rejected.empty(), n + ": saving the fields around the TIFF cover answers " + Describe(saved));
        tags::Info back;
        Check(tags::Read(subject.File(), back) == tags::Status::Ok && back.pictures.size() == 1 && back.pictures[0].data == tiff && back.pictures[0].mime == L"image/tiff", n + ": the TIFF cover is lost by an edit of the fields");
        const tags::Field* title = FindField(back, L"TITLE");
        Check(title != nullptr && title->values == Names({L"New " + kAccents}), n + ": the new title is not saved");
        const std::string sound = c.verify(Slurp(subject.File()));
        Check(sound.empty(), n + ": the file is damaged: " + sound);
        subject.Remember();

        tags::Info renamed = back;
        renamed.pictures[0].type = L"Back Cover";
        renamed.pictures[0].description = L"renamed";
        const tags::WriteResult moved = tags::Write(subject.File(), renamed);
        Check(moved.status == tags::Status::Ok, n + ": changing the type of the TIFF cover answers " + Describe(moved));
        Check(tags::Read(subject.File(), back) == tags::Status::Ok && back.pictures.size() == 1 && back.pictures[0].data == tiff && back.pictures[0].type == L"Back Cover" &&
                  back.pictures[0].description == L"renamed", n + ": the new type of the TIFF cover is not saved");
        subject.Remember();

        tags::Info more = back;
        more.pictures.push_back(MakePicture(Noise(300, 5), L"Artist"));
        ExpectStatus(tags::Write(subject.File(), more).status, tags::Status::Unsupported, n + ": a second picture of an unknown format");
        subject.Untouched(n + " after refusing a second unknown picture");
        tags::Info other = back;
        other.pictures[0].data[100] ^= 0x55;
        ExpectStatus(tags::Write(subject.File(), other).status, tags::Status::Unsupported, n + ": an altered TIFF cover");
        subject.Untouched(n + " after refusing an altered unknown picture");

        tags::Info bare = back;
        bare.pictures.clear();
        Check(tags::Write(subject.File(), bare).status == tags::Status::Ok, n + ": removing the TIFF cover");
        Check(tags::Read(subject.File(), back) == tags::Status::Ok && back.pictures.empty(), n + ": the TIFF cover is still there after its removal");
        Check(c.verify(Slurp(subject.File())).empty(), n + ": the file is damaged after the removal of the cover");
        Check(Leftovers(dir).empty(), n + ": a temporary file is left");
    }
}

// Devices and other things that are not files must be refused at once, never read.
void TestNotFiles() {
    for (const wchar_t* name : {L"CON", L"NUL", L"CONIN$", L"CONOUT$", L"COM1", L"PRN", L"AUX", L"\\\\.\\NUL", L"\\\\.\\pipe\\maximus-tags-test-no-such-pipe", L"\\\\.\\C:",
                                L"\\\\?\\GLOBALROOT\\Device\\Null", L"C:\\Windows\\NUL.mp3", L"C:\\", L"C:", L"\\", L"*.mp3", L"a?b.mp3", L"C:\\Windows\\win.ini:stream.mp3"}) {
        const std::string label = Utf8(name);
        tags::Info info;
        const tags::Status read = tags::Read(Path(name), info);
        Check(read != tags::Status::Ok, "Read of " + label + " answers " + StatusName(read));
        tags::Picture picture;
        Check(tags::ReadPicture(Path(name), picture) != tags::Status::Ok, "ReadPicture of " + label + " succeeds");
        const tags::WriteResult written = tags::Write(Path(name), TitleOnly(L"x"));
        Check(written.status != tags::Status::Ok, "Write to " + label + " answers " + Describe(written));
    }
}

// A body of zeros that takes no disk space, in front of and behind real frames: the file is above kInPlaceBytes, so the
// engine edits it in place (no copy of a gigabyte) and still checks that the audio data is the same.
void TestHugeFile(const Path& dir, const std::vector<Sample>& samples) {
    const Sample& donor = SampleNamed(samples, "mp3-v24");
    const std::wstring name = L"huge.mp3";
    const Path file = dir / name;
    const Bytes head = Mp3Frames(60, 100);
    const Bytes tail = Mp3Frames(40, 300);
    const Bytes tag = Id3Tag(4, {Id3Frame(4, "TIT2", Latin1Text("Old Title")), Id3Frame(4, "TPE1", Latin1Text("Old Artist"))}, 64 * 1024);
    const std::uint64_t size = tags::kInPlaceBytes + (24u << 20);
    HANDLE h = CreateFileW(Long(file).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        Skip("the file of more than 1 GiB cannot be created (error " + std::to_string(GetLastError()) + ")");
        return;
    }
    DWORD returned = 0;
    bool ok = DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr) != FALSE;
    const auto put = [&](std::uint64_t at, const Bytes& bytes) {
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(at);
        DWORD written = 0;
        return SetFilePointerEx(h, position, nullptr, FILE_BEGIN) && WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
    };
    ok = ok && put(0, tag) && put(tag.size(), head) && put(size - tail.size(), tail);
    CloseHandle(h);
    if (!ok) {
        Skip("a sparse file cannot be created here (error " + std::to_string(GetLastError()) + ")");
        DeleteFileW(Long(file).c_str());
        return;
    }
    const auto sound = [&](const char* when) {
        HANDLE r = CreateFileW(Long(file).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (r == INVALID_HANDLE_VALUE) return std::string("the file cannot be opened");
        LARGE_INTEGER length{};
        GetFileSizeEx(r, &length);
        Bytes start(1 << 20);
        DWORD got = 0;
        ReadFile(r, start.data(), static_cast<DWORD>(start.size()), &got, nullptr);
        start.resize(got);
        Bytes end(tail.size());
        LARGE_INTEGER at{};
        at.QuadPart = length.QuadPart - static_cast<LONGLONG>(tail.size());
        SetFilePointerEx(r, at, nullptr, FILE_BEGIN);
        ReadFile(r, end.data(), static_cast<DWORD>(end.size()), &got, nullptr);
        CloseHandle(r);
        int major = 0;
        size_t tagSize = 0;
        std::vector<Id3Item> frames;
        std::string error;
        if (static_cast<std::uint64_t>(length.QuadPart) != size) return std::string(when) + ": the size changed";
        if (!ParseId3(start, major, tagSize, frames, error)) return std::string(when) + ": " + error;
        if (tagSize != tag.size()) return std::string(when) + ": the tag moved the audio data";
        if (start.size() < tagSize + head.size() || !std::equal(head.begin(), head.end(), start.begin() + static_cast<std::ptrdiff_t>(tagSize))) {
            return std::string(when) + ": the first frames changed";
        }
        if (end != tail) return std::string(when) + ": the last frames changed";
        return std::string();
    };
    Check(sound("before").empty(), "the huge sample is valid: " + sound("before"));
    const auto began = Clock::now();
    tags::Info info;
    const tags::Status read = tags::Read(file, info);
    const double readSeconds = std::chrono::duration<double>(Clock::now() - began).count();
    Check(read == tags::Status::Ok && info.format == donor.format, std::string("Read of the huge file answers ") + StatusName(read));
    const auto wrote = Clock::now();
    const tags::WriteResult written = tags::Write(file, MakeInfo({MakeField(L"TITLE", {L"Huge " + kAccents}), MakeField(L"ARTIST", {kCjk}), MakeField(L"MY FIELD", {L"custom"})}));
    const double writeSeconds = std::chrono::duration<double>(Clock::now() - wrote).count();
    Check(written.status == tags::Status::Ok, "Write to the huge file answers " + Describe(written));
    const std::string after = sound("after");
    Check(after.empty(), "the huge file after Write: " + after);
    info = tags::Info{};
    Check(tags::Read(file, info) == tags::Status::Ok && FindField(info, L"TITLE") != nullptr && FindField(info, L"TITLE")->values == Names({L"Huge " + kAccents}),
          "the huge file carries the new title");
    Check(Leftovers(dir).empty(), "a temporary file is left next to the huge file");
    Note("file of " + std::to_string(size >> 20) + " MiB: Read " + std::to_string(readSeconds).substr(0, 5) + " s, in-place Write " + std::to_string(writeSeconds).substr(0, 5) + " s");
    DeleteFileW(Long(file).c_str());
}

void ErrorTests(const Sandbox& box, const std::vector<Sample>& samples, const std::string& only) {
    struct Stage {
        const char* label;
        std::function<void()> body;
    };
    std::vector<Stage> stages;
    const auto add = [&](const char* label, std::function<void()> body) {
        if (only.empty() || std::string(label).find(only) != std::string::npos) stages.push_back({label, std::move(body)});
    };
    // The slowest first; every stage works in a folder of its own.
    add("long paths", [&] { TestLongPaths(box.Folder(L"errors-long"), samples); });
    add("sharing", [&] { TestSharing(box.Folder(L"errors-sharing"), samples); });
    add("network path", [&] { TestNetworkPath(box.Folder(L"errors-network"), samples); });
    add("concurrency", [&] { TestConcurrentWriters(box.Folder(L"errors-concurrent"), samples); });
    add("huge file", [&] { TestHugeFile(box.Folder(L"errors-huge"), samples); });
    add("limits", [&] { TestLimits(box.Folder(L"errors-limits"), samples); });
    add("unknown pictures", [&] { TestUnknownPictures(box.Folder(L"errors-unknown")); });
    add("unicode paths", [&] { TestUnicodePaths(box.Folder(L"errors-unicode"), samples); });
    add("spellings", [&] { TestPathSpellings(box.Folder(L"errors-spellings"), samples); });
    add("read-only folder", [&] { TestReadOnlyFolder(box.Folder(L"errors-folder"), samples); });
    add("read-only", [&] { TestReadOnlyAttribute(box.Folder(L"errors-readonly"), samples); });
    add("extensions", [&] { TestExtensions(box.Folder(L"errors-extensions"), samples); });
    add("hostile files", [&] { TestHostileFiles(box.Folder(L"errors-hostile")); });
    add("links", [&] { TestLinks(box.Folder(L"errors-links"), samples); });
    add("not files", [&] { TestNotFiles(); });
    add("missing", [&] { TestMissing(box.Folder(L"errors-missing")); });

    std::atomic<size_t> next{0};
    const auto worker = [&] {
        for (;;) {
            const size_t i = next++;
            if (i >= stages.size()) return;
            const auto began = Clock::now();
            try {
                stages[i].body();
            } catch (const std::exception& e) {
                Check(false, std::string(stages[i].label) + ": the test threw " + e.what());
            }
            const double seconds = std::chrono::duration<double>(Clock::now() - began).count();
            if (seconds > 2.0) Note(std::string(stages[i].label) + " took " + std::to_string(seconds).substr(0, 4) + " s");
        }
    };
    const size_t count = std::min<size_t>(stages.size(), 6);
    std::vector<std::thread> pool;
    for (size_t i = 0; i < count; ++i) pool.emplace_back(worker);
    for (auto& t : pool) t.join();
}

// Mutation fuzzing -----------------------------------------------------------------------------------------------------

std::uint64_t g_fuzzSeed = 0x4D58;
Path g_keepDir;

// A call that hangs cannot be stopped from outside: the watchdog says where it hangs and ends the process.
class Watchdog {
public:
    Watchdog(size_t slots, std::chrono::seconds limit, std::function<void()> cleanup) : limit_(limit), cleanup_(std::move(cleanup)), slots_(slots), thread_([this] { Loop(); }) {}
    ~Watchdog() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

    void Begin(size_t slot, std::string what) {
        std::lock_guard<std::mutex> lock(mutex_);
        slots_[slot] = {Clock::now(), std::move(what), true};
    }
    void End(size_t slot) {
        std::lock_guard<std::mutex> lock(mutex_);
        slots_[slot].active = false;
    }

private:
    struct Slot {
        Clock::time_point since;
        std::string what;
        bool active = false;
    };
    void Loop() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!done_) {
            wake_.wait_for(lock, std::chrono::milliseconds(200));
            const auto now = Clock::now();
            for (const Slot& slot : slots_) {
                if (!slot.active || now - slot.since <= limit_) continue;
                Say(stderr, "FAIL: ", "hang: " + slot.what + " runs for more than " + std::to_string(limit_.count()) + " s");
                cleanup_();
                TerminateProcess(GetCurrentProcess(), 3);
            }
        }
    }
    std::chrono::seconds limit_;
    std::function<void()> cleanup_;
    std::vector<Slot> slots_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool done_ = false;
    std::thread thread_;
};

void PutInt(Bytes& b, size_t at, std::uint64_t value, size_t width, bool bigEndian) {
    for (size_t i = 0; i < width && at + i < b.size(); ++i) {
        const size_t shift = 8 * (bigEndian ? width - 1 - i : i);
        b[at + i] = static_cast<std::uint8_t>(value >> shift);
    }
}

// Byte-level damage, plus damage aimed at the numbers that look like sizes (they are what the parsers trust).
class Mutator {
public:
    explicit Mutator(const Bytes& original) {
        const size_t size = original.size();
        for (size_t at = 0; at + 4 <= size && sizes_.size() < 4096; ++at) {
            const std::uint32_t be = Be32At(original, at);
            const std::uint32_t le = Le32At(original, at);
            if (be >= 4 && be <= size) {
                sizes_.push_back({at, true});
            } else if (le >= 4 && le <= size) {
                sizes_.push_back({at, false});
            }
        }
        id3_ = size > 10 && std::memcmp(original.data(), "ID3", 3) == 0;
    }

    std::string Apply(Bytes& b, std::mt19937_64& rng) const {
        std::string how;
        const size_t steps = 1 + rng() % 3;
        for (size_t i = 0; i < steps && !b.empty(); ++i) {
            if (!how.empty()) how += ", ";
            how += One(b, rng);
        }
        return how;
    }

private:
    struct SizeAt {
        size_t at;
        bool bigEndian;
    };

    std::string One(Bytes& b, std::mt19937_64& rng) const {
        const auto below = [&](size_t n) { return n == 0 ? size_t{0} : static_cast<size_t>(rng() % n); };
        const auto block = [&] { return 1 + below(rng() % 8 == 0 ? 4096 : 64); };
        const auto hex = [](std::uint64_t v) {
            char text[24];
            std::snprintf(text, sizeof(text), "%llx", static_cast<unsigned long long>(v));
            return std::string(text);
        };
        const size_t size = b.size();
        const auto wide = [&] {
            const size_t at = below(size);
            const std::uint64_t v = rng() % 2 ? 0xFFFFFFFFFFFFFFFFull : 0x7FFFFFFFFFFFFFFFull;
            PutInt(b, at, v, 8, rng() % 2 == 0);
            return "u64@" + std::to_string(at) + "=" + hex(v);
        };
        switch (rng() % 18) {
        case 0:
        case 1:
        case 2: {
            const size_t n = 1 + below(8);
            for (size_t i = 0; i < n; ++i) b[below(size)] ^= static_cast<std::uint8_t>(1 + below(255));
            return "flip" + std::to_string(n);
        }
        case 3:
        case 4: {
            const size_t n = 1 + below(8);
            for (size_t i = 0; i < n; ++i) b[below(std::min<size_t>(size, 512))] = static_cast<std::uint8_t>(rng());
            return "head" + std::to_string(n);
        }
        case 5: {
            const size_t n = 1 + below(8);
            for (size_t i = 0; i < n; ++i) b[size - 1 - below(std::min<size_t>(size, 512))] = static_cast<std::uint8_t>(rng());
            return "tail" + std::to_string(n);
        }
        case 6:
        case 7: {
            const size_t cut = rng() % 3 == 0 ? below(std::min<size_t>(size, 64)) : rng() % 2 ? below(size) : size - 1 - below(std::min<size_t>(size, 16));
            b.resize(cut);
            return "cut@" + std::to_string(cut);
        }
        case 8: {
            const size_t n = rng() % 4 == 0 ? 1 + below(65536) : block();
            const std::uint8_t fill = rng() % 3 == 0 ? 0 : rng() % 2 ? 0xFF : static_cast<std::uint8_t>(rng());
            const bool random = rng() % 2 == 0;
            for (size_t i = 0; i < n; ++i) b.push_back(random ? static_cast<std::uint8_t>(rng()) : fill);
            return "append" + std::to_string(n);
        }
        case 9: {
            const size_t at = below(size + 1);
            Bytes extra(block());
            for (auto& v : extra) v = static_cast<std::uint8_t>(rng());
            b.insert(b.begin() + static_cast<std::ptrdiff_t>(at), extra.begin(), extra.end());
            return "insert@" + std::to_string(at) + "+" + std::to_string(extra.size());
        }
        case 10: {
            const size_t at = below(size);
            const size_t n = std::min(block(), size - at);
            b.erase(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + n));
            return "delete@" + std::to_string(at) + "-" + std::to_string(n);
        }
        case 11: {
            const size_t at = below(size);
            const size_t n = std::min(block(), size - at);
            const Bytes copy(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + n));
            b.insert(b.begin() + static_cast<std::ptrdiff_t>(at), copy.begin(), copy.end());
            return "repeat@" + std::to_string(at) + "x" + std::to_string(n);
        }
        case 12: {
            const size_t at = below(size);
            const size_t n = std::min(block(), size - at);
            std::fill_n(b.begin() + static_cast<std::ptrdiff_t>(at), n, std::uint8_t{0});
            return "zero@" + std::to_string(at) + "x" + std::to_string(n);
        }
        case 13: {
            if (size < 16) return "none";
            const size_t a = below(size - 8);
            const size_t c = below(size - 8);
            const size_t n = std::min<size_t>(1 + below(64), 8);
            for (size_t i = 0; i < n; ++i) std::swap(b[a + i], b[c + i]);
            return "swap@" + std::to_string(a) + "," + std::to_string(c);
        }
        case 14: {
            if (id3_) {
                static const std::uint32_t sizes[] = {0, 1, 0x7F7F7F7F, 0x00200000, 0x7F, 0x4000, 0x10000000, 0x0FFFFFFF};
                const std::uint32_t v = sizes[below(std::size(sizes))];
                for (size_t i = 0; i < 4; ++i) b[6 + i] = static_cast<std::uint8_t>((v >> (7 * (3 - i))) & 0x7F);
                return "id3size=" + hex(v);
            }
            return wide();
        }
        case 15: return wide();
        default: {
            const bool aimed = !sizes_.empty() && rng() % 4 != 0;
            const SizeAt target = aimed ? sizes_[below(sizes_.size())] : SizeAt{below(size) & ~size_t{3}, rng() % 2 == 0};
            const std::uint32_t old = target.at + 4 <= size ? (target.bigEndian ? Be32At(b, target.at) : Le32At(b, target.at)) : 0;
            const std::uint32_t options[] = {0, 1, 0x7FFFFFFF, 0x80000000u, 0xFFFFFFFFu, 0x00FFFFFF, 0x01000000, 0x10000000, 0x40000000, static_cast<std::uint32_t>(size),
                                             static_cast<std::uint32_t>(size + 1), static_cast<std::uint32_t>(size * 2), old - 1, old + 1, old * 2, old << 8, old >> 8, 0xFFFF, 0x10000};
            const std::uint32_t v = options[below(std::size(options))];
            PutInt(b, target.at, v, 4, target.bigEndian);
            return std::string(aimed ? "size@" : "u32@") + std::to_string(target.at) + "=" + hex(v);
        }
        }
    }

    std::vector<SizeAt> sizes_;
    bool id3_ = false;
};

tags::Info RichInfo(const Caps& caps) {
    tags::Info info = StandardInfo();
    for (auto& f : UnicodeInfo().fields) info.fields.push_back(std::move(f));
    for (auto& f : CustomInfo(caps).fields) info.fields.push_back(std::move(f));
    info.pictures = PictureSet(caps);
    return info;
}

struct FuzzBase {
    std::string label;
    std::wstring ext;
    Bytes bytes;
    Mutator mutator;
};

struct FuzzStats {
    static constexpr size_t kStatuses = 8;
    std::array<std::atomic<int>, kStatuses> reads{};
    std::array<std::atomic<int>, kStatuses> writes{};
    std::atomic<int> mutants{0};
    std::atomic<int> faults{0};
    std::mutex mutex;
    std::vector<std::string> faultNotes;
    std::map<std::string, int> reasons;
    std::map<std::string, std::vector<std::string>> examples;
    std::pair<double, std::string> slowest{0.0, {}};

    void Fault(const std::string& where) {
        ++faults;
        std::lock_guard<std::mutex> lock(mutex);
        if (faultNotes.size() < 4) faultNotes.push_back(where);
    }
    void Why(const char* call, tags::Status status, const std::wstring& detail, const std::string& where) {
        std::string text = Utf8(detail);
        for (char& c : text) {
            if (c >= '0' && c <= '9') c = '#';
        }
        const std::string key = std::string(call) + " " + StatusName(status) + ": " + text.substr(0, 90);
        std::lock_guard<std::mutex> lock(mutex);
        ++reasons[key];
        auto& list = examples[key];
        if (list.size() < 3) list.push_back(where);
    }
    void Time(double seconds, const std::string& where) {
        std::lock_guard<std::mutex> lock(mutex);
        if (seconds > slowest.first) slowest = {seconds, where};
    }
};

std::string Summary(const std::array<std::atomic<int>, FuzzStats::kStatuses>& counts) {
    std::string text;
    for (size_t i = 0; i < counts.size(); ++i) {
        if (counts[i] != 0) text += std::string(text.empty() ? "" : " ") + StatusName(static_cast<tags::Status>(i)) + "=" + std::to_string(counts[i].load());
    }
    return text;
}

// Empty when the result of a Read makes sense.
std::string Insane(const tags::Info& info) {
    std::set<std::wstring> names;
    for (const auto& f : info.fields) {
        if (f.name.empty()) return "a field has no name";
        if (f.values.empty()) return "the field " + Utf8(f.name) + " has no value";
        if (!names.insert(f.name).second) return "the field " + Utf8(f.name) + " is listed twice";
        for (const auto& v : f.values) {
            if (v.empty()) return "the field " + Utf8(f.name) + " has an empty value";
        }
    }
    for (const auto& p : info.pictures) {
        if (p.data.empty()) return "a picture has no data";
    }
    if (info.format.empty()) return "the format is empty";
    const tags::AudioProperties& a = info.audio;
    if (a.lengthMs < 0 || a.bitrate < 0 || a.sampleRate < 0 || a.channels < 0 || a.bitsPerSample < 0) return "an audio property is negative";
    return {};
}

bool Crashed(const std::wstring& detail) { return detail.find(L"crash in TagLib") != std::wstring::npos; }

void FuzzOne(const FuzzBase& base, size_t iteration, const Path& dir, Watchdog& dog, size_t slot, FuzzStats& stats) {
    std::mt19937_64 rng(Fnv(Bytes(base.label.begin(), base.label.end())) ^ ((iteration + 1) * 0x9E3779B97F4A7C15ull) ^ g_fuzzSeed);
    Bytes mutant = base.bytes;
    const std::string how = base.mutator.Apply(mutant, rng);
    const std::string where = base.label + " #" + std::to_string(iteration) + " [" + how + "]";
    const Path file = dir / (L"fuzz." + base.ext);
    SetFileAttributesW(Long(file).c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!WriteAll(file, mutant)) {
        Check(false, where + ": the mutant cannot be written");
        return;
    }
    ++stats.mutants;
    const auto began = Clock::now();
    const auto guarded = [&](const char* step, const auto& body) {
        dog.Begin(slot, where + ": " + step);
        body();
        dog.End(slot);
    };

    tags::Info info;
    std::wstring detail;
    tags::Status read = tags::Status::Failed;
    guarded("Read", [&] { read = tags::Read(file, info, {}, &detail); });
    ++stats.reads[static_cast<size_t>(read)];
    if (read != tags::Status::Ok) stats.Why("Read", read, detail, where);
    if (Crashed(detail)) stats.Fault(where + ": Read");
    Check(read == tags::Status::Ok || (info.format.empty() && info.fields.empty() && info.pictures.empty()), where + ": a failed Read leaves data in the output");
    Check(read != tags::Status::Ok || Insane(info).empty(), where + ": Read returns an impossible result: " + Insane(info));
    Check(read != tags::Status::NotFound, where + ": Read of an existing file answers NotFound");

    tags::Info light;
    tags::Status lightRead = tags::Status::Failed;
    guarded("Read (light)", [&] { lightRead = tags::Read(file, light, {false, false}); });
    Check(read != tags::Status::Ok || lightRead == tags::Status::Ok, where + ": the light Read fails where the full Read works");
    tags::Picture cover;
    tags::Status coverRead = tags::Status::Failed;
    guarded("ReadPicture", [&] { coverRead = tags::ReadPicture(file, cover); });
    Check(coverRead != tags::Status::Ok || cover.data.empty() || !cover.mime.empty() || tags::ImageMimeType(cover.data).empty(), where + ": ReadPicture lost the mime type");
    Check(Slurp(file) == mutant, where + ": reading changed the file");

    // A mutant that reads fine costs a whole copy, edit, check and replace: only every third one is written (one that does
    // not read is refused at once, so all of them are tried).
    if (read != tags::Status::Ok || iteration % 3 == 0) {
        tags::Info asked;
        const std::wstring title = L"Fuzz " + std::to_wstring(iteration) + L" " + kAccents;
        switch ((iteration / 3) % 3) {
        case 0: asked = TitleOnly(title); break;
        case 1:
            asked = read == tags::Status::Ok ? info : tags::Info{};
            asked.fields.push_back(MakeField(L"Fuzz Field", {kCjk}));
            break;
        default: asked = RichInfo(Caps{}); break;
        }
        std::erase_if(asked.fields, [](const tags::Field& f) { return tags::NormalizeFieldName(f.name) == L"TITLE"; });
        asked.fields.push_back(MakeField(L"TITLE", {title}));
        tags::WriteResult written;
        guarded("Write", [&] { written = tags::Write(file, asked); });
        ++stats.writes[static_cast<size_t>(written.status)];
        if (written.status != tags::Status::Ok) stats.Why("Write", written.status, written.detail, where);
        if (written.status == tags::Status::Failed && !g_keepDir.empty()) {
            std::wstring name = FromUtf8(base.label) + L"-" + std::to_wstring(iteration);
            std::replace_if(name.begin(), name.end(), [](wchar_t c) { return c == L' ' || c == L'(' || c == L')'; }, L'_');
            WriteAll(g_keepDir / (name + L"." + base.ext), mutant);
        }
        if (Crashed(written.detail)) stats.Fault(where + ": Write");
        const Bytes after = Slurp(file);
        if (written.status != tags::Status::Ok) {
            Check(after == mutant, where + ": Write answered " + Describe(written) + " and changed the file");
        } else {
            tags::Info back;
            tags::Status again = tags::Status::Failed;
            guarded("Read after Write", [&] { again = tags::Read(file, back); });
            Check(again == tags::Status::Ok, where + ": the file written cannot be read: " + StatusName(again));
            Check(again != tags::Status::Ok || back.format == info.format || read != tags::Status::Ok, where + ": Write changed the format from " + Utf8(info.format) + " to " + Utf8(back.format));
            const tags::Field* stored = FindField(back, L"TITLE");
            const bool titleRejected = std::find(written.rejected.begin(), written.rejected.end(), L"TITLE") != written.rejected.end();
            Check(titleRejected || (stored != nullptr && std::find(stored->values.begin(), stored->values.end(), title) != stored->values.end()), where + ": the new title is not in the file written");
            if (again == tags::Status::Ok) Check(Insane(back).empty(), where + ": Read after Write returns an impossible result: " + Insane(back));
        }
    }
    const Names left = Leftovers(dir);
    if (!left.empty()) {
        Check(false, where + ": a temporary file is left: " + Utf8(left.front()));
        for (const auto& name : left) DeleteFileW(Long(dir / name).c_str());
    }
    stats.Time(std::chrono::duration<double>(Clock::now() - began).count(), where);
}

// `perBase` mutants of every sample, and of the same sample after Write filled it with fields and pictures.
void RunFuzz(const Sandbox& box, const std::vector<Sample>& samples, const std::string& only, size_t perBase) {
    std::vector<FuzzBase> bases;
    const Path baseDir = box.Folder(L"fuzz-bases");
    for (const Sample& s : samples) {
        if (!only.empty() && s.name.find(only) == std::string::npos) continue;
        bases.push_back({s.name, s.ext, s.bytes, Mutator(s.bytes)});
        const Path file = baseDir / (FromUtf8(s.name) + L"." + s.ext);
        if (!WriteAll(file, s.bytes)) continue;
        if (tags::Write(file, RichInfo(s.caps)).status != tags::Status::Ok) continue;
        Bytes tagged = Slurp(file);
        if (tagged != s.bytes) bases.push_back({s.name + " (tagged)", s.ext, tagged, Mutator(tagged)});
    }
    constexpr size_t kChunk = 8;
    const size_t chunks = (perBase + kChunk - 1) / kChunk;
    const size_t total = bases.size() * chunks;
    const unsigned count = std::clamp(std::thread::hardware_concurrency(), 2u, 12u);
    FuzzStats stats;
    std::atomic<size_t> next{0};
    std::atomic<size_t> skipped{0};
    const auto deadline = g_started + std::chrono::seconds(48);
    Watchdog dog(count, std::chrono::seconds(20), [&] { Wipe(box.Root()); });
    const auto worker = [&](size_t slot) {
        const Path dir = box.Folder(L"fuzz-" + std::to_wstring(slot));
        for (;;) {
            const size_t job = next++;
            if (job >= total) return;
            const FuzzBase& base = bases[job / chunks];
            const size_t first = (job % chunks) * kChunk;
            for (size_t i = first; i < std::min(first + kChunk, perBase); ++i) {
                if (Clock::now() > deadline) {
                    ++skipped;
                    continue;
                }
                try {
                    FuzzOne(base, i, dir, dog, slot, stats);
                } catch (const std::exception& e) {
                    Check(false, base.label + " #" + std::to_string(i) + ": the test threw " + e.what());
                }
            }
        }
    };
    std::vector<std::thread> pool;
    for (size_t i = 0; i < count; ++i) pool.emplace_back(worker, i);
    for (auto& t : pool) t.join();
    Note("fuzz: " + std::to_string(stats.mutants.load()) + " mutants of " + std::to_string(bases.size()) + " files (seed " + std::to_string(g_fuzzSeed) + "); Read " + Summary(stats.reads) +
         "; Write " + Summary(stats.writes) + "; slowest " + std::to_string(stats.slowest.first).substr(0, 5) + " s (" + stats.slowest.second + ")");
    if (stats.faults != 0) {
        std::string text = "fuzz: " + std::to_string(stats.faults.load()) + " crashes inside TagLib were caught by the engine, for instance:";
        for (const auto& note : stats.faultNotes) text += "\n    " + note;
        Note(text);
    }
    {
        std::string text = "fuzz: why calls failed:";
        std::vector<std::pair<int, std::string>> ranked;
        for (const auto& [reason, n] : stats.reasons) ranked.push_back({n, reason});
        std::sort(ranked.rbegin(), ranked.rend());
        for (size_t i = 0; i < ranked.size() && i < 24; ++i) {
            text += "\n    " + std::to_string(ranked[i].first) + " x " + ranked[i].second;
            if (ranked[i].second.find("Failed") != std::string::npos || ranked[i].second.find("Unsupported: picture") != std::string::npos) {
                for (const auto& example : stats.examples[ranked[i].second]) text += "\n        e.g. " + example;
            }
        }
        Note(text);
    }
    Check(skipped * 10 < perBase * bases.size() * 9, "the fuzz stage ran out of time: " + std::to_string(skipped.load()) + " mutants were not tried");
    if (skipped != 0) Note("fuzz: " + std::to_string(skipped.load()) + " mutants were left out to keep the whole test within the 60 s of CTest");
}

void Battery(const Sample& s, const Path& dir) {
    Lab lab(s, dir);
    CheckInitial(lab);
    CheckStandard(lab);
    CheckUnicode(lab);
    CheckMultiAndCustom(lab);
    CheckPictures(lab);
    CheckRemoval(lab);
    CheckGrowAndShrink(lab);
    CheckFileProperties(lab);
    CheckOddNumbers(lab);
    CheckRejections(lab);
    CheckBadPictures(lab);
    CheckDeterminism(lab, dir);
}

void RunBatteries(const Sandbox& box, const std::vector<Sample>& samples, const std::string& only) {
    std::atomic<size_t> next{0};
    const auto worker = [&] {
        for (;;) {
            const size_t i = next++;
            if (i >= samples.size()) return;
            const Sample& s = samples[i];
            if (!only.empty() && s.name.find(only) == std::string::npos) continue;
            try {
                Battery(s, box.Folder(FromUtf8(s.name)));
            } catch (const std::exception& e) {
                Check(false, s.name + ": the test threw " + e.what());
            }
        }
    };
    const unsigned count = std::clamp(std::thread::hardware_concurrency(), 2u, 12u);
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < count; ++i) pool.emplace_back(worker);
    for (auto& t : pool) t.join();
}

} // namespace

int main(int argc, char** argv) {
    std::string only;
    std::string stage;
    bool map = false;
    bool errorsOnly = false;
    bool fuzzOnly = false;
    size_t fuzzCount = 150;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool hasValue = i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0;
        if (arg == "--only" && i + 1 < argc) only = argv[++i];
        if (arg == "--map") map = true;
        if (arg == "--seed" && i + 1 < argc) g_fuzzSeed = std::strtoull(argv[++i], nullptr, 0);
        if (arg == "--keep" && i + 1 < argc) {
            g_keepDir = std::filesystem::absolute(Path(std::string_view(argv[++i])));
            std::error_code ec;
            std::filesystem::create_directories(g_keepDir, ec);
        }
        if (arg == "--errors") {
            errorsOnly = true;
            if (hasValue) stage = argv[++i];
        }
        if (arg == "--fuzz") {
            fuzzOnly = true;
            if (hasValue) fuzzCount = std::strtoull(argv[++i], nullptr, 10);
        }
    }
    Sandbox box;
    Check(!tags::StandardFields().empty(), "StandardFields is not empty");
    if (map) {
        MapReport(box);
        return 0;
    }
    const auto start = Clock::now();
    const std::vector<Sample> samples = AllSamples();
    const bool all = !errorsOnly && !fuzzOnly && only.empty();
    if (!errorsOnly && !fuzzOnly) RunBatteries(box, samples, only);
    const auto batteries = Clock::now();
    if (errorsOnly || all) ErrorTests(box, samples, stage);
    if (fuzzOnly || all) RunFuzz(box, samples, only, fuzzCount);
    std::printf("%.1f s (formats %.1f s)\n", std::chrono::duration<double>(Clock::now() - start).count(), std::chrono::duration<double>(batteries - start).count());
    std::printf("[%s Tags] %d checks, %d failed, %d skipped\n", g_failures == 0 ? "OK" : "FAIL", g_checks.load(), g_failures.load(), g_skips.load());
    return g_failures == 0 ? 0 : 1;
}
