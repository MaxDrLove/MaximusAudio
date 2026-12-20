// Which media formats this Windows installation can handle: the list of file extensions the studio accepts, the
// installed Media Foundation decoders (and the Microsoft Store extension that adds a missing one), the registered file
// readers and the HDR capability of the displays. Feeds the player page file dialogs and its format report. All
// queries are synchronous and cheap enough for a button click on the UI thread.
#include "MediaFormats.h"

#include "StudioCore.h"

#include <dxgi1_6.h>
#include <mfapi.h>
#include <mferror.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>

namespace maximus_studio::formats {
namespace {

using Microsoft::WRL::ComPtr;

// Locale independent per-character lowercase, enough for ASCII file extensions.
std::wstring Lower(std::wstring_view text) {
    std::wstring out(text);
    for (auto& c : out) c = static_cast<wchar_t>(towlower(c));
    return out;
}

// A codec the report checks: display name, video or audio, the Media Foundation subtype GUID used to look up a
// decoder, and, for codecs Windows ships as an optional Store extension, the Store product id and its name.
// storeId and storeName are null for codecs that are built in.
struct Known {
    const wchar_t* name;
    bool video;
    const GUID* subtype;
    const wchar_t* storeId;
    const wchar_t* storeName;
};

// Official Microsoft extensions (product IDs checked on apps.microsoft.com).
constexpr wchar_t kHevc[] = L"9NMZLZ57R3T7", kVp9[] = L"9N4D0MSMP0PT", kAv1[] = L"9MVZQVXJBQ9V", kMpeg2[] = L"9N95Q1ZZPMH4",
                  kWebMedia[] = L"9N5TDP8VCMHS";

// Codecs probed by Inspect, videos first. Opus and Vorbis come from the same Store package (Web Media Extensions).
const Known kCodecs[] = {
    {L"H.264 (AVC)", true, &MFVideoFormat_H264, nullptr, nullptr},
    {L"H.265 (HEVC)", true, &MFVideoFormat_HEVC, kHevc, L"HEVC Video Extensions"},
    {L"VP9", true, &MFVideoFormat_VP90, kVp9, L"VP9 Video Extensions"},
    {L"AV1", true, &MFVideoFormat_AV1, kAv1, L"AV1 Video Extension"},
    {L"MPEG-2", true, &MFVideoFormat_MPEG2, kMpeg2, L"MPEG-2 Video Extension"},
    {L"VC-1", true, &MFVideoFormat_WVC1, nullptr, nullptr},
    {L"WMV 9", true, &MFVideoFormat_WMV3, nullptr, nullptr},
    {L"MPEG-4 Part 2", true, &MFVideoFormat_MP4V, nullptr, nullptr},
    {L"Motion JPEG", true, &MFVideoFormat_MJPG, nullptr, nullptr},
    {L"AAC", false, &MFAudioFormat_AAC, nullptr, nullptr},
    {L"MP3", false, &MFAudioFormat_MP3, nullptr, nullptr},
    {L"FLAC", false, &MFAudioFormat_FLAC, nullptr, nullptr},
    {L"ALAC", false, &MFAudioFormat_ALAC, nullptr, nullptr},
    {L"Opus", false, &MFAudioFormat_Opus, kWebMedia, L"Web Media Extensions"},
    {L"Vorbis", false, &MFAudioFormat_Vorbis, kWebMedia, L"Web Media Extensions"},
    {L"Dolby Digital (AC-3)", false, &MFAudioFormat_Dolby_AC3, nullptr, nullptr},
    {L"Dolby Digital Plus (E-AC-3)", false, &MFAudioFormat_Dolby_DDPlus, nullptr, nullptr},
    {L"WMA", false, &MFAudioFormat_WMAudioV9, nullptr, nullptr},
};

// Number of registered Media Foundation transforms (decoders) for a subtype. `flags` selects all transforms or only
// hardware ones. The activation objects returned by MFTEnumEx are released here; only the count is needed.
UINT32 CountDecoders(bool video, const GUID& subtype, UINT32 flags) {
    MFT_REGISTER_TYPE_INFO input{video ? MFMediaType_Video : MFMediaType_Audio, subtype};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(video ? MFT_CATEGORY_VIDEO_DECODER : MFT_CATEGORY_AUDIO_DECODER, flags, &input, nullptr, &activates, &count)))
        return 0;
    for (UINT32 i = 0; i < count; ++i) activates[i]->Release();
    CoTaskMemFree(activates);
    return count;
}

} // namespace

const std::vector<std::wstring>& MediaExtensions() {
    // Extensions with a Media Foundation file handler on Windows 10/11; the aliases of MPEG-4 (3gpp 3gp2 3g2 mp4v) and ADTS
    // (adts) were checked by opening a generated sample renamed to each of them with the source resolver.
    static const std::vector<std::wstring> extensions = {
        L"mp3", L"aac", L"adts", L"m4a", L"flac", L"wav", L"ogg", L"oga", L"opus", L"wma", L"ac3", L"ec3", L"aiff", L"aif", L"amr",
        L"mka", L"mpa", L"weba", L"mp4", L"m4v", L"mkv", L"webm", L"avi", L"mov", L"wmv", L"wm", L"asf", L"ts", L"m2ts", L"mts",
        L"m2t", L"mpg", L"mpeg", L"vob", L"3gp", L"3gpp", L"3g2", L"3gp2", L"mp4v", L"wtv", L"dvr-ms"};
    return extensions;
}

// Accepts a leading dot and any letter case. Only extensions that Media Foundation reads as video are listed; the
// others (audio containers) are played without a picture.
bool IsVideoExtension(std::wstring_view extension) {
    static constexpr std::wstring_view videos[] = {L"mp4", L"m4v", L"mkv", L"webm", L"avi", L"mov", L"wmv", L"wm", L"asf", L"ts",
                                                   L"m2ts", L"mts", L"m2t", L"mpg", L"mpeg", L"vob", L"3gp", L"3gpp", L"3g2",
                                                   L"3gp2", L"mp4v", L"wtv", L"dvr-ms"};
    if (!extension.empty() && extension.front() == L'.') extension.remove_prefix(1);
    const std::wstring lower = Lower(extension);
    return std::find(std::begin(videos), std::end(videos), lower) != std::end(videos);
}

// True when the file extension is one of MediaExtensions (case-insensitive); the dot of the extension is skipped.
bool IsMediaFile(const std::filesystem::path& path) {
    std::wstring ext = Lower(path.extension().wstring());
    if (ext.empty()) return false;
    ext.erase(0, 1);
    const auto& all = MediaExtensions();
    return std::find(all.begin(), all.end(), ext) != all.end();
}

// Playlist file types the studio can import (M3U, PLS, ASX, XSPF, WPL and similar); parsed in MediaLinks.cpp.
const std::vector<std::wstring>& PlaylistExtensions() {
    static const std::vector<std::wstring> extensions = {L"m3u", L"m3u8", L"pls", L"asx", L"wax", L"wvx", L"xspf", L"wpl", L"zpl",
                                                         L"b4s", L"jspf", L"smil", L"cue", L"mpcpl"};
    return extensions;
}

// Semicolon separated wildcard patterns (for example star dot m3u;star dot pls), the format of a Win32 file dialog
// filter entry.
std::wstring PlaylistPatterns() {
    std::wstring patterns;
    for (const auto& ext : PlaylistExtensions()) patterns += (patterns.empty() ? L"*." : L";*.") + ext;
    return patterns;
}

// Filter pattern of the open-file dialog: every playable media extension followed by the playlist ones.
std::wstring OpenFileFilter() {
    std::wstring filter;
    for (const auto& ext : MediaExtensions()) filter += (filter.empty() ? L"*." : L";*.") + ext;
    return filter + L";" + PlaylistPatterns();
}

// Deep link that opens the Microsoft Store page of an app in the Store application.
std::wstring StoreUri(std::wstring_view productId) { return L"ms-windows-store://pdp/?ProductId=" + std::wstring(productId); }

// Collects the report in three steps: 1) for each known codec, ask Media Foundation for any decoder and for a
// hardware one; 2) check which file extensions have a registered byte-stream handler (the Windows file reader); 3) list
// the displays with their size and HDR state. The lite startup flavour of Media Foundation avoids starting the full
// platform just to enumerate transforms.
Report Inspect() {
    Report report;
    const bool started = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    for (const Known& known : kCodecs) {
        Codec codec;
        codec.name = known.name;
        codec.video = known.video;
        codec.available = CountDecoders(known.video, *known.subtype, MFT_ENUM_FLAG_ALL) > 0;
        codec.hardware = known.video && CountDecoders(known.video, *known.subtype, MFT_ENUM_FLAG_HARDWARE) > 0;
        if (known.storeId) {
            codec.storeId = known.storeId;
            codec.storeName = known.storeName;
        }
        report.codecs.push_back(std::move(codec));
    }
    if (started) MFShutdown();

    HKEY handlers = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Media Foundation\\ByteStreamHandlers", 0, KEY_READ,
                      &handlers) == ERROR_SUCCESS) {
        for (const auto& ext : MediaExtensions()) {
            HKEY handler = nullptr;
            if (RegOpenKeyExW(handlers, (L"." + ext).c_str(), 0, KEY_READ, &handler) == ERROR_SUCCESS) {
                RegCloseKey(handler);
                report.containers.push_back(ext);
            } else {
                report.missingContainers.push_back(ext);
            }
        }
        RegCloseKey(handlers);
    }

    ComPtr<IDXGIFactory1> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a, adapter.Reset()) {
            ComPtr<IDXGIOutput> output;
            for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o, output.Reset()) {
                ComPtr<IDXGIOutput6> output6;
                DXGI_OUTPUT_DESC1 desc{};
                if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc))) continue;
                Display display;
                display.name = desc.DeviceName;
                display.width = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
                display.height = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
                // HDR means the display runs in the HDR10 colour space (full range RGB, ST 2084 curve, BT.2020 primaries).
                display.hdr = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                display.maxNits = desc.MaxLuminance;
                report.displays.push_back(std::move(display));
            }
        }
    }
    return report;
}

// Builds the multi-line text of the report. CR LF line breaks because it is shown in a Win32 edit control. Bullets
// and dashes use Unicode escapes so the source stays ASCII.
std::wstring Describe(const Report& report) {
    std::wstring text;
    for (const bool video : {true, false}) {
        text += video ? Tr(L"Video decoders:") : Tr(L"Audio decoders:");
        text += L"\r\n";
        for (const Codec& codec : report.codecs) {
            if (codec.video != video) continue;
            text += L"  \u2022 " + codec.name + L" \u2014 ";
            if (codec.available) text += codec.hardware ? Tr(L"available (hardware acceleration)") : Tr(L"available");
            else if (!codec.storeName.empty()) text += TrFormat(L"missing: %ls (Microsoft Store)", codec.storeName.c_str());
            else text += Tr(L"missing");
            text += L"\r\n";
        }
    }
    const auto join = [](const std::vector<std::wstring>& items) {
        std::wstring list;
        for (const auto& item : items) list += (list.empty() ? L"" : L", ") + item;
        return list;
    };
    if (!report.containers.empty()) text += TrFormat(L"Readable file types: %ls", join(report.containers).c_str()) + L"\r\n";
    if (!report.missingContainers.empty())
        text += TrFormat(L"File types without a Windows reader: %ls", join(report.missingContainers).c_str()) + L"\r\n";
    text += Tr(L"Displays:");
    text += L"\r\n";
    if (report.displays.empty()) text += L"  \u2022 " + std::wstring(Tr(L"No display information.")) + L"\r\n";
    for (const Display& display : report.displays)
        text += L"  \u2022 " + (display.hdr ? TrFormat(L"%d × %d, HDR on (peak %d nits)", display.width, display.height,
                                                     static_cast<int>(display.maxNits))
                                            : TrFormat(L"%d × %d, HDR off", display.width, display.height)) +
                L"\r\n";
    text += Tr(L"4K/UHD and HDR depend on these decoders, the graphics card and the display. HDR videos are shown in HDR only when HDR is turned on in the Windows display settings.");
    return text;
}

} // namespace maximus_studio::formats
