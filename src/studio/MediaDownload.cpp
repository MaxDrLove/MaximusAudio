// Implementation of the download and conversion helpers declared in MediaDownload.h. Downloads use the shared WinHTTP
// stream (Network.h); conversions use the WinRT MediaTranscoder. Both write to a temporary sibling file of the
// destination. Radio recordings also use this mechanism, but a user stop finalizes the file instead of deleting it.
#include "MediaDownload.h"
#include "IptvUpdate.h"
#include "MediaFormats.h"
#include "MediaLinks.h"

#include <roapi.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.MediaProperties.h>
#include <winrt/Windows.Media.Transcoding.h>
#include <winrt/Windows.Storage.h>
#include <algorithm>
#include <array>
#include <memory>

namespace maximus_studio::download {

namespace {
namespace fs = std::filesystem;
constexpr HRESULT kCancelled = HRESULT_FROM_WIN32(ERROR_CANCELLED);
constexpr HRESULT kInvalid = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

// RAII owner of the temporary output file. The destructor deletes the temp file unless Commit already moved it, which
// is how every early return in Save and Convert cleans up. The destination is validated here: it must be absolute,
// have a known media extension and no colon in the file name (that would address an NTFS alternate data stream).
// Reserve a sibling file and publish it without replacing an existing destination.
struct Output {
    fs::path path;
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~Output() {
        Close();
        if (!path.empty()) DeleteFileW(path.c_str());
    }
    void Close() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
    }
    // Create reserves a unique name (Maximus-GUID plus the target extension) next to the destination using CREATE_NEW,
    // so two concurrent saves cannot collide; the real name only appears at Commit.
    HRESULT Create(const fs::path& destination) {
        if (!destination.is_absolute() || !formats::IsMediaFile(destination) ||
            destination.filename().native().find(L':') != std::wstring::npos) return E_INVALIDARG;
        if (GetFileAttributesW(destination.c_str()) != INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
        GUID id{};
        HRESULT hr = CoCreateGuid(&id);
        if (FAILED(hr)) return hr;
        wchar_t suffix[40]{};
        StringFromGUID2(id, suffix, ARRAYSIZE(suffix));
        const auto temp = destination.parent_path() / (std::wstring(L"Maximus-") + suffix + destination.extension().wstring());
        handle = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
        path = temp;
        return S_OK;
    }
    // Moves the finished temp file to its final name. An empty file is rejected as invalid, and MoveFileEx without
    // MOVEFILE_REPLACE_EXISTING fails if the user created the destination in the meantime, so nothing is overwritten.
    HRESULT Commit(const fs::path& destination, Progress* progress) {
        Close();
        if (progress && progress->cancel.Cancelled()) return kCancelled;
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) return HRESULT_FROM_WIN32(GetLastError());
        if (!info.nFileSizeHigh && !info.nFileSizeLow) return kInvalid;
        if (!MoveFileExW(path.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) return HRESULT_FROM_WIN32(GetLastError());
        path.clear();
        return S_OK;
    }
};

// Re-encodes `source` into the temp file with the Windows MediaTranscoder. The encoder profile is chosen from the temp
// file extension (high quality audio presets; automatic quality for MP4). Progress is reported as 0..100 percent and
// polled every 50 ms, which also lets a cancel request abort the async operation. May throw winrt::hresult_error;
// Convert catches it.
HRESULT Transcode(const fs::path& source, const fs::path& temp, Progress& progress) {
    using namespace winrt::Windows::Media::MediaProperties;
    using namespace winrt::Windows::Media::Transcoding;
    using winrt::Windows::Storage::StorageFile;
    MediaEncodingProfile profile{nullptr};
    const auto ext = temp.extension().wstring();
    if (!_wcsicmp(ext.c_str(), L".mp3")) profile = MediaEncodingProfile::CreateMp3(AudioEncodingQuality::High);
    else if (!_wcsicmp(ext.c_str(), L".m4a")) profile = MediaEncodingProfile::CreateM4a(AudioEncodingQuality::High);
    else if (!_wcsicmp(ext.c_str(), L".wav")) profile = MediaEncodingProfile::CreateWav(AudioEncodingQuality::High);
    else if (!_wcsicmp(ext.c_str(), L".flac")) profile = MediaEncodingProfile::CreateFlac(AudioEncodingQuality::High);
    else if (!_wcsicmp(ext.c_str(), L".wma")) profile = MediaEncodingProfile::CreateWma(AudioEncodingQuality::High);
    else if (!_wcsicmp(ext.c_str(), L".mp4")) profile = MediaEncodingProfile::CreateMp4(VideoEncodingQuality::Auto);
    else return E_INVALIDARG;
    const auto input = StorageFile::GetFileFromPathAsync(source.native()).get();
    const auto output = StorageFile::GetFileFromPathAsync(temp.native()).get();
    MediaTranscoder encoder;
    const auto ready = encoder.PrepareFileTranscodeAsync(input, output, profile).get();
    if (!ready.CanTranscode()) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    if (progress.cancel.Cancelled()) return kCancelled;
    progress.total = 100;
    const auto task = ready.TranscodeAsync();
    // A late WinRT callback must not reference the modal dialog's stack.
    const auto completed = std::make_shared<std::atomic<uint64_t>>(0);
    task.Progress([completed](auto const&, double percent) {
        *completed = static_cast<uint64_t>(std::clamp(percent, 0., 100.));
    });
    while (task.Status() == winrt::Windows::Foundation::AsyncStatus::Started) {
        progress.done = completed->load();
        if (progress.cancel.Cancelled()) { task.Cancel(); break; }
        Sleep(50);
    }
    task.get();
    progress.done = 100;
    return S_OK;
}
}

// Windows reserves device names (CON, PRN, AUX, NUL, COM1-9, LPT1-9) even with an extension, so such a stem gets a
// leading underscore. Characters below 32 and the reserved set are replaced; the length cap of 120 leaves room for a
// folder path and extension within the legacy path limit.
std::wstring SafeFileName(std::wstring_view name) {
    std::wstring result(name.substr(0, 120));
    for (auto& ch : result)
        if (ch < 32 || wcschr(L"<>:\"/\\|?*", ch)) ch = L'_';
    while (!result.empty() && (result.back() == L'.' || result.back() == L' ' || IS_HIGH_SURROGATE(result.back()))) result.pop_back();
    if (result.empty()) return L"Maximus";
    const auto stem = result.substr(0, result.find(L'.'));
    if (!_wcsicmp(stem.c_str(), L"CON") || !_wcsicmp(stem.c_str(), L"PRN") || !_wcsicmp(stem.c_str(), L"AUX") ||
        !_wcsicmp(stem.c_str(), L"NUL") || (stem.size() == 4 && iswdigit(stem[3]) &&
        (!_wcsnicmp(stem.c_str(), L"COM", 3) || !_wcsnicmp(stem.c_str(), L"LPT", 3)))) result.insert(0, 1, L'_');
    return result;
}

bool DirectLink(std::wstring_view url) {
    return media::IsWebLink(url) && media::ClassifyLink(url) == media::LinkKind::Stream;
}

namespace {
// Follow at most five redirects, never from HTTPS to plain HTTP.
HRESULT OpenMedia(net::HttpStream& stream, std::wstring url, net::Cancellation& cancel) {
    for (int hop = 0;; ++hop) {
        const HRESULT hr = stream.OpenDownload(url, cancel);
        if (FAILED(hr)) return hr;
        const DWORD status = stream.Status();
        if (status == 200) return S_OK;
        const auto location = stream.Header(L"Location");
        if (hop == 5 || location.empty() || (status != 301 && status != 302 && status != 303 && status != 307 && status != 308))
            return HRESULT_FROM_WIN32(ERROR_BAD_NET_RESP);
        auto next = media::ResolveLink(url, location);
        if (!DirectLink(next) || (!_wcsnicmp(url.c_str(), L"https:", 6) && _wcsnicmp(next.c_str(), L"https:", 6)))
            return E_ACCESSDENIED;
        url = std::move(next);
    }
}

HRESULT WriteChunk(HANDLE file, const char* bytes, DWORD count) {
    DWORD written = 0;
    if (!WriteFile(file, bytes, count, &written, nullptr)) return HRESULT_FROM_WIN32(GetLastError());
    return written == count ? S_OK : HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
}

std::wstring_view AudioFrame(std::string_view bytes) {
    const auto b = reinterpret_cast<const unsigned char*>(bytes.data());
    if (bytes.size() < 7 || b[0] != 0xff) return {};
    if ((b[1] & 0xf6) == 0xf0 && (b[2] & 0x3c) < 0x34) return L".aac";
    if ((b[1] & 0xe6) == 0xe2 && (b[1] & 0x18) != 0x08 && (b[2] & 0x0c) != 0x0c && (b[2] & 0xf0) != 0xf0)
        return L".mp3";
    return {};
}

// Station URLs often have no extension. Only skip a partial first frame if the station declares the same codec.
std::wstring_view RadioExtension(std::string_view& bytes, const std::wstring& type) {
    if (bytes.size() < 16) return {};
    if (bytes.starts_with("fLaC")) return L".flac";
    if (bytes.starts_with("OggS") && (bytes.find("OpusHead") != bytes.npos || bytes.find("\x01vorbis") != bytes.npos))
        return L".ogg";
    const bool aac = !_wcsicmp(type.c_str(), L"audio/aac") || !_wcsicmp(type.c_str(), L"audio/aacp");
    if (bytes.starts_with("ID3") && bytes[3] >= 2 && bytes[3] <= 4) return aac ? L".aac" : L".mp3";
    if (const auto ext = AudioFrame(bytes); !ext.empty()) return ext;
    if (!aac && _wcsicmp(type.c_str(), L"audio/mpeg") && _wcsicmp(type.c_str(), L"audio/mp3")) return {};
    for (size_t i = 1; i < bytes.size(); ++i) {
        const auto ext = AudioFrame(bytes.substr(i));
        if (ext == (aac ? L".aac" : L".mp3")) {
            bytes.remove_prefix(i);
            return ext;
        }
    }
    return {};
}
}

HRESULT RecordRadio(std::wstring url, std::wstring_view station, const fs::path& folder, Progress& progress, fs::path& saved) {
    saved.clear();
    if (!DirectLink(url) || !folder.is_absolute()) return E_INVALIDARG;
    if (progress.cancel.Cancelled()) return kCancelled;
    net::HttpStream stream;
    HRESULT hr = OpenMedia(stream, std::move(url), progress.cancel);
    if (FAILED(hr)) return hr;
    // OpenDownload never requests ICY metadata. Refuse unsolicited interleaving rather than corrupting the file.
    const auto interval = stream.Header(L"icy-metaint");
    if (!interval.empty() && interval != L"0") return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    auto type = stream.Header(L"Content-Type");
    type = type.substr(0, type.find(L';'));

    std::array<char, 32768> buffer;
    DWORD size = 0;
    std::string_view chunk;
    std::wstring_view ext;
    while (size < 2048) {
        DWORD read = 0;
        hr = stream.Read(buffer.data() + size, 2048 - size, read);
        if (FAILED(hr)) return hr;
        size += read;
        if (read && size < 512) continue;
        chunk = {buffer.data(), size};
        ext = RadioExtension(chunk, type);
        if (!ext.empty() || !read) break;
    }
    if (ext.empty()) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (ec) return HRESULT_FROM_WIN32(ec.value());
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[40]{};
    swprintf_s(stamp, L" - %04u-%02u-%02u %02u-%02u-%02u-%03u", now.wYear, now.wMonth, now.wDay,
               now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    const auto destination = folder / (SafeFileName(station) + stamp + std::wstring(ext));
    Output output;
    hr = output.Create(destination);
    if (FAILED(hr)) return hr;
    for (;;) {
        hr = WriteChunk(output.handle, chunk.data(), static_cast<DWORD>(chunk.size()));
        if (FAILED(hr)) break;
        progress.done += chunk.size();
        if (progress.cancel.Cancelled()) break;
        hr = stream.Read(buffer.data(), static_cast<DWORD>(buffer.size()), size);
        if (hr == kCancelled) hr = S_OK;
        if (FAILED(hr) || !size) break;
        chunk = {buffer.data(), size};
    }
    // A dropped connection must not discard hours of successfully recorded audio.
    if (!progress.done) return hr;
    if (!FlushFileBuffers(output.handle)) return HRESULT_FROM_WIN32(GetLastError());
    const HRESULT committed = output.Commit(destination, nullptr);
    if (FAILED(committed)) return committed;
    saved = destination;
    return hr;
}

// Unlike radio, a file download must complete and match the advertised length.
HRESULT Save(std::wstring url, const fs::path& destination, Progress& progress) {
    if (progress.cancel.Cancelled()) return kCancelled;
    if (!DirectLink(url)) return E_INVALIDARG;
    Output output;
    HRESULT hr = output.Create(destination);
    if (FAILED(hr)) return hr;
    net::HttpStream stream;
    hr = OpenMedia(stream, std::move(url), progress.cancel);
    if (FAILED(hr)) return hr;
    constexpr uint64_t limit = 16ull << 30;
    const auto length = stream.Header(L"Content-Length");
    uint64_t expected = 0;
    if (!length.empty()) {
        if (length.find_first_not_of(L"0123456789") != length.npos) return kInvalid;
        expected = _wcstoui64(length.c_str(), nullptr, 10);
        if (!expected) return kInvalid;
        if (expected > limit) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    } else if (stream.Header(L"Transfer-Encoding").empty()) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    progress.total = expected;
    uint64_t size = 0;
    std::array<char, 65536> buffer;
    std::string sample;
    bool validated = false;
    for (;;) {
        if (progress.cancel.Cancelled()) return kCancelled;
        DWORD read = 0;
        hr = stream.Read(buffer.data(), static_cast<DWORD>(buffer.size()), read);
        if (FAILED(hr)) return hr;
        if (!validated) {
            sample.append(buffer.data(), std::min<size_t>(read, 4096 - sample.size()));
            if (sample.size() == 4096 || !read) {
                // Accepted signatures: anything IsMediaSample knows, RIFF WAVE or AVI containers, and the ASF/WMA
                // header GUID (30 26 B2 75 8E 66 CF 11).
                if (!iptv::IsMediaSample(sample) && !(sample.size() >= 12 && sample.starts_with("RIFF") &&
                    (sample.compare(8, 4, "WAVE") == 0 || sample.compare(8, 4, "AVI ") == 0)) &&
                    !sample.starts_with("\x30\x26\xb2\x75\x8e\x66\xcf\x11")) return kInvalid;
                validated = true;
            }
        }
        if (!read) break;
        if (size + read > limit) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        hr = WriteChunk(output.handle, buffer.data(), read);
        if (FAILED(hr)) return hr;
        size += read;
        progress.done = size;
    }
    if (!size || (expected && size != expected)) return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
    if (!FlushFileBuffers(output.handle)) return HRESULT_FROM_WIN32(GetLastError());
    return output.Commit(destination, &progress);
}

// Converts a local media file to the format implied by the destination extension. The WinRT transcoder needs an
// initialised apartment on this worker thread, hence RoInitialize/RoUninitialize around the call.
HRESULT Convert(const fs::path& source, const fs::path& destination, Progress& progress) {
    if (progress.cancel.Cancelled()) return kCancelled;
    if (!source.is_absolute() || !formats::IsMediaFile(source)) return E_INVALIDARG;
    Output output;
    HRESULT hr = output.Create(destination);
    if (FAILED(hr)) return hr;
    // The file is created with CREATE_NEW and closed again: the transcoder opens the same path itself.
    output.Close();
    hr = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(hr)) return hr;
    try {
        hr = Transcode(source, output.path, progress);
    } catch (const winrt::hresult_error& error) {
        hr = progress.cancel.Cancelled() ? kCancelled : error.code().value;
    }
    RoUninitialize();
    return FAILED(hr) ? hr : output.Commit(destination, &progress);
}

} // namespace maximus_studio::download
