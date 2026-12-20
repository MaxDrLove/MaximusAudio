// Offline test of the media download and conversion layer (MediaDownload.h): file names, link filtering, saving a
// file served over HTTP, cancellation, and conversion between audio and video containers with the Media Foundation
// transcoder.
// Run: maximus_studio_download_test with no argument (CTest name maximus_studio_download, timeout 180 s). Exit code 0
// means every check passed; each failure is reported on stderr as FAIL.
// Isolation: nothing leaves the machine. The server is the studio own cast::FileServer bound to 127.0.0.1, and every
// file lives in a folder of the temp directory named after the process id, removed at the end of the run.
#include "MediaDownload.h"
#include "Casting.h"

#include <cstdio>
#include <fstream>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Editing.h>
#include <winrt/Windows.Media.MediaProperties.h>
#include <winrt/Windows.Media.Transcoding.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.UI.h>

using namespace maximus_studio;
namespace fs = std::filesystem;

// Whole content of a file as raw bytes, for exact before and after comparisons and for container signature checks.
std::string Bytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

// Generates a one second solid color WMV (Wvga) as the source of the video conversion check, so the test needs no
// media fixture in the repository. Returns false when the system transcoder refuses to render it.
bool MakeVideo(const fs::path& path) {
    using namespace winrt::Windows::Media;
    using namespace winrt::Windows::Media::MediaProperties;
    std::ofstream(path, std::ios::binary).close();
    const auto file = winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(path.native()).get();
    Editing::MediaComposition movie;
    movie.Clips().Append(Editing::MediaClip::CreateFromColor({255, 35, 60, 180}, std::chrono::seconds(1)));
    const auto profile = MediaEncodingProfile::CreateWmv(VideoEncodingQuality::Wvga);
    return movie.RenderToFileAsync(file, Editing::MediaTrimmingPreference::Precise, profile).get() ==
           Transcoding::TranscodeFailureReason::None;
}

// Runs every check in one pass over a single scratch folder. A failed check is counted and the run goes on, so one
// report lists all the regressions; the process exit code is 1 as soon as one check failed.
int wmain() {
    winrt::init_apartment();
    const auto root = fs::temp_directory_path() / (L"MaximusDownload-" + std::to_wstring(GetCurrentProcessId()));
    if (!fs::create_directory(root)) return 1;
    int failures = 0;
    const auto check = [&](bool ok, const char* what, HRESULT hr = S_OK) {
        if (!ok) {
            std::fprintf(stderr, "FAIL: %s (0x%08lX)\n", what, static_cast<unsigned long>(hr));
            ++failures;
        }
    };
    try {
        // Titles become file names: Windows reserved device names, trailing dots or spaces and path separators must be
        // neutralized so a hostile or odd title can never escape the target folder or produce an unusable name.
        check(download::SafeFileName(L"aux. ") == L"_aux" && download::SafeFileName(L"a/b:c") == L"a_b_c", "safe names");
        // Only a web link to a media stream is downloadable: streaming service pages, HLS playlists and local file URLs
        // are refused up front instead of saving a useless page.
        check(!download::DirectLink(L"https://youtu.be/example") && !download::DirectLink(L"https://example.org/live.m3u8") &&
              !download::DirectLink(L"file:///C:/song.wav"), "no service pages, playlists or local URLs");
        // Fixture: one second of a 44.1 kHz 16 bit stereo PCM WAV (a 100 sample sawtooth), written byte by byte so the
        // size fields in the RIFF header are exact: 36 + data bytes for the file and 176400 data bytes (44100 frames x 4).
        const auto wave = root / L"original.wav", saved = root / L"copy.wav", audio = root / L"result.mp3";
        std::string wav = "RIFF";
        const auto number = [&](unsigned n, int count) {
            while (count--) { wav.push_back(static_cast<char>(n & 255)); n >>= 8; }
        };
        number(36 + 176400, 4);
        wav += "WAVEfmt ";
        number(16, 4); number(1, 2); number(2, 2); number(44100, 4); number(176400, 4);
        number(4, 2); number(16, 2);
        wav += "data";
        number(176400, 4);
        for (int i = 0; i < 44100; ++i) {
            number(i % 100 * 20, 2);
            number(i % 100 * 20, 2);
        }
        std::ofstream(wave, std::ios::binary) << wav;
        // Download over the loopback: the saved file must be byte identical to the served one and the progress counters
        // (done and total) must both reach the exact size.
        cast::FileServer server;
        std::wstring url;
        download::Progress transfer;
        HRESULT hr = server.Serve(wave, L"127.0.0.1", url);
        if (SUCCEEDED(hr)) hr = download::Save(url, saved, transfer);
        check(SUCCEEDED(hr) && Bytes(saved) == wav && transfer.done == wav.size() && transfer.total == wav.size(), "loopback WAV", hr);
        // A second save to the same target must fail and leave the first copy untouched: a download never destroys a file.
        check(FAILED(download::Save(url, saved, transfer)) && Bytes(saved) == wav, "no overwrite");
        // A token cancelled before the start must end with ERROR_CANCELLED and leave no target file behind.
        download::Progress stopped;
        stopped.cancel.Cancel();
        check(download::Save(url, audio, stopped) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && !fs::exists(audio), "cancel");
        server.Close();
        // Conversion with the system transcoder. MP3 is accepted with either an ID3 tag or a raw frame sync byte (255),
        // and more than 1000 bytes proves real audio was encoded rather than an empty container.
        download::Progress encode;
        hr = download::Convert(wave, audio, encode);
        const auto mp3 = Bytes(audio);
        check(SUCCEEDED(hr) && mp3.size() > 1000 && (mp3.starts_with("ID3") || static_cast<unsigned char>(mp3[0]) == 255), "WAV to MP3", hr);
        fs::path recorded;
        download::Progress radio;
        hr = server.Serve(audio, L"127.0.0.1", url);
        if (SUCCEEDED(hr)) hr = download::RecordRadio(url, L"Test:FM/1", root / L"Radio", radio, recorded);
        check(hr == S_OK && recorded.parent_path() == root / L"Radio" && recorded.filename().wstring().starts_with(L"Test_FM_1 - ") &&
              recorded.extension() == L".mp3" && Bytes(recorded) == mp3, "radio keeps original MP3 in a new folder", hr);
        server.Close();
        if (!recorded.empty()) fs::remove(recorded);
        check(download::RecordRadio(url, L"Test", root / L"Radio", stopped, recorded) == HRESULT_FROM_WIN32(ERROR_CANCELLED) &&
              recorded.empty(), "stopping before connection leaves no recording");
        const auto live = root / L"live.mp3";
        const std::string frame = std::string("\xff\xfb\x90\x64") + std::string(413, '\0');
        std::ofstream(live, std::ios::binary) << frame.substr(160) << frame << frame;
        download::Progress joined;
        hr = server.Serve(live, L"127.0.0.1", url);
        if (SUCCEEDED(hr)) hr = download::RecordRadio(url, L"Live", root / L"Radio", joined, recorded);
        check(hr == S_OK && Bytes(recorded) == frame + frame && joined.done == 2 * frame.size(),
              "radio joins a running station at the first complete MP3 frame", hr);
        server.Close();
        if (!recorded.empty()) fs::remove(recorded);
        // Every other output format is recognized by its magic bytes within the first 4 bytes (the MP4 box type sits at
        // offset 4); the progress must end at 100 percent. The WAV target is converted from the MP3 to prove decoding.
        for (const auto& [name, signature] : std::initializer_list<std::pair<const char*, const char*>>{
                 {"result.m4a", "ftyp"}, {"result.flac", "fLaC"}, {"result.wma", "\x30\x26\xb2\x75"},
                 {"result.wav", "RIFF"}}) {
            download::Progress conversion;
            const auto output = root / name;
            hr = download::Convert(output.extension() == L".wav" ? audio : wave, output, conversion);
            const auto bytes = Bytes(output);
            check(SUCCEEDED(hr) && bytes.size() > 1000 && bytes.find(signature) <= 4 && conversion.done == 100, name, hr);
        }
        // Same no-overwrite contract for conversion, and a cancelled conversion must not leave a partial output.
        check(download::Convert(wave, audio, encode) == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS) &&
              Bytes(audio) == mp3, "conversion preserves existing output");
        check(download::Convert(wave, root / L"cancelled.mp3", stopped) == HRESULT_FROM_WIN32(ERROR_CANCELLED) &&
              !fs::exists(root / L"cancelled.mp3"), "cancel conversion");
        // Video: WMV to MP4 must keep a video track (the vide handler), then the MP4 is saved over the loopback too.
        const auto video = root / L"original.wmv", mp4 = root / L"movie.mp4";
        check(MakeVideo(video), "generate WMV");
        download::Progress movie;
        hr = download::Convert(video, mp4, movie);
        check(SUCCEEDED(hr) && Bytes(mp4).find("ftyp") == 4 && Bytes(mp4).find("vide") != std::string::npos, "WMV to MP4", hr);
        download::Progress copy;
        hr = server.Serve(mp4, L"127.0.0.1", url);
        if (SUCCEEDED(hr)) hr = download::Save(url, root / L"copy.mp4", copy);
        check(SUCCEEDED(hr) && Bytes(root / L"copy.mp4") == Bytes(mp4), "loopback MP4", hr);
        server.Close();
        // A server answering with an HTML page under a WAV name must be rejected as invalid data and not saved: the
        // content is validated, not only the URL extension.
        std::ofstream(wave, std::ios::binary) << "<html>Not audio</html>";
        hr = server.Serve(wave, L"127.0.0.1", url);
        if (SUCCEEDED(hr)) hr = download::Save(url, root / L"bad.wav", copy);
        check(hr == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) && !fs::exists(root / L"bad.wav"), "reject a fake WAV", hr);
        download::Progress badRadio;
        hr = download::RecordRadio(url, L"Not audio", root / L"Radio", badRadio, recorded);
        check(hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) && recorded.empty() && fs::is_empty(root / L"Radio"),
              "a station serving HTML creates no recording", hr);
        // After all the failures and cancellations above, no temporary file with the Maximus- prefix may remain.
        for (const auto& file : fs::directory_iterator(root))
            check(!file.path().filename().wstring().starts_with(L"Maximus-"), "no partial output");
    } catch (const winrt::hresult_error& e) {
        check(false, "creating video fixture", e.code().value);
    }
    for (const auto& file : fs::directory_iterator(root)) fs::remove(file.path());
    fs::remove(root);
    winrt::uninit_apartment();
    return failures ? 1 : 0;
}
