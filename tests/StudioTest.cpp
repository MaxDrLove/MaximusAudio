// StudioTest: end-to-end tests of the Maximus Studio application. One executable, several modes picked by the first
// command line argument (CTest names from CMakeLists.txt in brackets):
//   no argument        opens the real studio window in a private registry and scripts every page: profiles, EQ,
//                      Player sources, tags, settings, tray, power button (maximus_studio_compositions, 90 s)
//   --autoeq-catalog   catalog of headphone measurements and its parsers (maximus_studio_autoeq_catalog)
//   --autoeq-picker    only the Auto EQ picker part of the window run, no CTest entry of its own
//   --mixer-session    the volume mixer against two real WASAPI sessions, then local playback; exit code 77 = skipped
//                      when there is no active output (maximus_studio_mixer, 90 s)
//   --language <dir>   language detection, embedded and on-disk catalogs, translatable text coverage of the sources
//                      under the project directory (maximus_studio_language, 20 s)
//   --analysis         sample formats, EQ band layout, visualizer spectrum (maximus_studio_analysis, 20 s)
//   --media            JSON, LRC lyrics, playlists, links, radio directory, redirects (maximus_studio_media, 20 s)
//   --gallery <dir> [--shots] [tags|all]   page layout at several window sizes, optional screenshots into dir (see
//                      StudioGallery.cpp; maximus_studio_gallery, 120 s)
//   --proxy-dialog / --output-dialog   the two modal dialogs on their own (20 s for the proxy one)
//   --iptv-live <slug>... / --search-live <query>...   manual checks against the live Internet, never run by CTest
// Isolation: every mode that reads or writes settings runs inside RunIsolated (IsolatedRun.h), which redirects HKLM and
// HKCU to private hives (PrivateRegistry.h), so the machine and the user settings are never touched. The network is
// replaced by fake transports (FakeWebScope, FakeDiscoveryScope, FakeMediaTransport) so the default modes are offline
// and deterministic; temporary folders are created under the temp directory and removed at the end.
// Exit code: 0 when every check passed, 1 on any failure; each group prints an OK or FAIL line and Fail names the step.
#include <winsock2.h>
#include "StudioCore.h"
#include "Casting.h"
#include "FrameBudget.h"
#include "IcyMetadata.h"
#include "IptvLists.h"
#include "IptvUpdate.h"
#include "Karaoke.h"
#include "LocalMedia.h"
#include "Lyrics.h"
#include "MediaFormats.h"
#include "MediaLinks.h"
#include "MediaMetadata.h"
#include "MediaTags.h"
#include "Mixer.h"
#include "MaximusSettings.h"
#include "Network.h"
#include "NetworkMedia.h"
#include "OnlineServices.h"
#include "OpenCatalogs.h"
#include "OutputOptionsDialog.h"
#include "ProxyDialog.h"
#include "ProxyPool.h"
#include "UnicodeText.h"
#include "IsolatedRun.h"
#include "SpectrumAnalysis.h"
#include "StudioGallery.h"
#include "StudioPages.h"
#include "TagEditor.h"
#include "AutoEq.h"
#include "AutoEqMeasurement.h"
#include "AutoEqCatalog.h"
#include "Subtitles.h"
#include "VideoPanel.h"
#include "resource.h"
#include <commctrl.h>
#include <colordlg.h>
#include <sddl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace maximus_studio;
// The Player's source list, in the order of its combo: This computer (8) comes before External media (9).
constexpr int kSourceLocal = 8, kSourceNetwork = 10, kSourceQueue = 11, kSourceCount = 12;
// The studio window being driven; the timer callback Drive reads it, and Drive closes it when the script is over.
HWND active = nullptr;
// Result of the script that ran inside the studio window, read after RunStudio returns.
bool passed = false;
// Set by --autoeq-picker: Exercise stops after the Auto EQ picker part.
bool catalogUiOnly = false;
using Microsoft::WRL::ComPtr;
// A WASAPI audio session created on the default output with a unique display name, so that the Mixer test can find it in
// the session list and drive its volume, mute and channel levels without touching the sessions of other applications.
struct PrivateSession {
    ComPtr<IAudioClient> stream;
    ComPtr<ISimpleAudioVolume> volume;
    ComPtr<IChannelAudioVolume> channels;
    std::wstring name;

    HRESULT Open(IMMDevice* device) {
        GUID id{};
        HRESULT hr = CoCreateGuid(&id);
        if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                                                  reinterpret_cast<void**>(stream.GetAddressOf()));
        WAVEFORMATEX* format = nullptr;
        if (SUCCEEDED(hr)) hr = stream->GetMixFormat(&format);
        if (SUCCEEDED(hr)) hr = stream->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST,
                                                    0, 0, format, &id);
        CoTaskMemFree(format);
        ComPtr<IAudioSessionControl> control;
        if (SUCCEEDED(hr)) hr = stream->GetService(IID_PPV_ARGS(&control));
        if (SUCCEEDED(hr)) hr = stream->GetService(IID_PPV_ARGS(&volume));
        if (SUCCEEDED(hr)) hr = stream->GetService(IID_PPV_ARGS(&channels));
        wchar_t guid[39]{};
        StringFromGUID2(id, guid, ARRAYSIZE(guid));
        name = std::wstring(L"Test Maximus ") + guid;
        if (SUCCEEDED(hr)) hr = control->SetDisplayName(name.c_str(), nullptr);
        return hr;
    }
};
// The session under test and a second one that must stay untouched (the witness); both null outside --mixer-session.
PrivateSession* target = nullptr;
PrivateSession* witness = nullptr;
bool (*liveDrive)(HWND) = nullptr; // --iptv-live: what the studio window runs instead of the scripted checks

// Prints the failed step to stderr and returns false, so that a check can end with return Fail(what).
bool Fail(const char* step) {
    std::fprintf(stderr, "Failure: %s\n", step);
    return false;
}

// The window frame, the header gradient and the page share one continuous pink to cyan backdrop: samples the erased
// window (pink on the left clearly redder than the cyan on the right, by 35 and 25 levels), checks that the page paints
// the same pixels as the dialog behind it, and on Windows 11 that the caption bar color matches the gradient top to
// within 3 levels per channel, so no seam shows between the frame and the client area.
bool ContinuousBackdrop(HWND dlg, HWND page) {
    RECT r{}, frame{};
    GetClientRect(dlg, &r);
    GetWindowRect(dlg, &frame);
    HDC screen = GetDC(dlg);
    HDC dc = CreateCompatibleDC(screen);
    HBITMAP image = CreateCompatibleBitmap(screen, frame.right-frame.left, frame.bottom-frame.top);
    ReleaseDC(dlg, screen);
    bool ok = false;
    if (dc && image) {
        auto old = SelectObject(dc, image);
        POINT sample{2, 60};
        MapWindowPoints(page, dlg, &sample, 1);
        SendMessageW(dlg, WM_ERASEBKGND, reinterpret_cast<WPARAM>(dc), 0);
        const auto seam = GetPixel(dc, r.right/2, 0);
        const auto rose = GetPixel(dc, 2, r.bottom/2), cyan = GetPixel(dc, r.right-3, r.bottom/2);
        const auto behind = GetPixel(dc, sample.x, sample.y);
        SendMessageW(page, WM_ERASEBKGND, reinterpret_cast<WPARAM>(dc), 0);
        ok = rose != CLR_INVALID && cyan != CLR_INVALID && behind != CLR_INVALID &&
             GetRValue(rose) > GetRValue(cyan) + 35 && GetBValue(cyan) > GetRValue(cyan) + 25 &&
             behind == GetPixel(dc, 2, 60);
        OSVERSIONINFOEXW win11{sizeof(win11)};
        win11.dwBuildNumber = 22000;
        if (ok && VerifyVersionInfoW(&win11, VER_BUILDNUMBER, VerSetConditionMask(0, VER_BUILDNUMBER, VER_GREATER_EQUAL))) {
            POINT clientOrigin{};
            ClientToScreen(dlg, &clientOrigin);
            // DWMWA_CAPTION_COLOR is writable here: check the pixels of the composed frame.
            ok = PrintWindow(dlg, dc, PW_RENDERFULLCONTENT) != FALSE;
            const auto bar = GetPixel(dc, (frame.right-frame.left)/2, (clientOrigin.y-frame.top)/2);
            ok = ok && bar != CLR_INVALID && seam != CLR_INVALID && GetBValue(seam) > GetGValue(seam) + 35 &&
                 std::abs(GetRValue(bar) - GetRValue(seam)) <= 3 && std::abs(GetGValue(bar) - GetGValue(seam)) <= 3 &&
                 std::abs(GetBValue(bar) - GetBValue(seam)) <= 3;
        }
        SelectObject(dc, old);
    }
    if (dc) DeleteDC(dc);
    if (image) DeleteObject(image);
    return ok;
}

// The navigation strip shows its eight tabs on a single row without overlap, the arrow keys move between pages, there
// is no Apply or Close button, no area of the window overlaps another, and decoration (icons, gradient) is switched off
// in Windows high contrast mode and on otherwise. Runs first because every later check relies on this layout.
bool MixerLayout(HWND dlg) {
    HWND nav = GetDlgItem(dlg, IDC_SECTION);
    if (TabCtrl_GetItemCount(nav) != 8 || TabCtrl_GetRowCount(nav) != 1) return Fail("eight tabs on a single row");
    RECT strip{}, tab{};
    GetClientRect(nav, &strip);
    for (int i = 0; i < TabCtrl_GetItemCount(nav); ++i) {
        const LONG previous = tab.right;
        if (!TabCtrl_GetItemRect(nav, i, &tab) || tab.left < previous || tab.right > strip.right || tab.bottom > strip.bottom)
            return Fail("tab overlapping another or outside the strip");
    }
    SetFocus(nav);
    TabCtrl_SetCurFocus(nav, 4); // Visualizer, then right arrow: Mixer
    SendMessageW(nav, WM_KEYDOWN, VK_RIGHT, 0);
    HWND mixer = GetDlgItem(dlg, IDD_MIXER);
    wchar_t title[64]{};
    GetDlgItemTextW(dlg, IDC_PAGE_TITLE, title, ARRAYSIZE(title));
    if (!IsWindowVisible(mixer) || wcscmp(title, Tr(L"Volume mixer and preamp")) || IsWindowVisible(GetDlgItem(dlg, IDD_SOUND)) ||
        GetDlgItem(dlg, IDOK) || GetDlgItem(dlg, IDCANCEL))
        return Fail("keyboard navigation, without Apply or Close button (the X closes)");
    RECT side{}, page{}, footer{}, client{};
    GetWindowRect(nav, &side);
    GetWindowRect(mixer, &page);
    GetWindowRect(GetDlgItem(dlg, IDC_STATUS), &footer);
    GetClientRect(dlg, &client);
    MapWindowPoints(dlg, nullptr, reinterpret_cast<POINT*>(&client), 2);
    if (side.bottom > page.top || page.bottom > footer.top || page.right > client.right)
        return Fail("overlapping window areas");
    HIGHCONTRASTW hc{sizeof(hc)};
    if (!SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0)) return Fail("reading the Windows contrast setting");
    const auto icons = TabCtrl_GetImageList(nav);
    if (hc.dwFlags & HCF_HIGHCONTRASTON) {
        if (icons) return Fail("decoration active in high contrast");
    } else {
        if (!ContinuousBackdrop(dlg, mixer)) return Fail("continuous pink/cyan gradient between the window and the page");
        BUTTON_IMAGELIST action{}, refresh{};
        if (!icons || ImageList_GetImageCount(icons) != TabCtrl_GetItemCount(nav) ||
            !Button_GetImageList(GetDlgItem(GetDlgItem(dlg, IDD_SOUND), IDC_EFFECTS), &action) || !action.himl ||
            action.himl == BCCL_NOGLYPH ||
            !Button_GetImageList(GetDlgItem(mixer, IDC_RESCAN), &refresh) || !refresh.himl || refresh.himl == BCCL_NOGLYPH)
            return Fail("icons for the strip, the actions and the on-demand pages");
    }
    std::printf("Studio: DPI=%u; navigation=%ld px; page=%ld x %ld px.\n", GetDpiForWindow(dlg),
                side.right - side.left, page.right - page.left, page.bottom - page.top);
    return true;
}

bool PlayerPlaysLocalFile(HWND dlg);

// Mixer page against two real WASAPI sessions: gain, mute and the stereo trims reach only the selected session (levels
// within 0.001), the witness session is left unchanged, and a refresh keeps the identity of the selection while
// rereading an external volume change. Finishes with the local playback check.
bool ExerciseSessions(HWND dlg) {
    if (!MixerLayout(dlg)) return false;
    HWND mixer = GetDlgItem(dlg, IDD_MIXER);
    const auto select = [mixer](const std::wstring& name) {
        const auto row = SendDlgItemMessageW(mixer, IDC_SESSIONS, LB_FINDSTRINGEXACT, -1,
                                             reinterpret_cast<LPARAM>(name.c_str()));
        if (row < 0) return false;
        SendDlgItemMessageW(mixer, IDC_SESSIONS, LB_SETCURSEL, row, 0);
        SendMessageW(mixer, WM_COMMAND, MAKEWPARAM(IDC_SESSIONS, LBN_SELCHANGE), 0);
        return true;
    };
    if (!select(target->name)) return Fail("private WASAPI session not found");
    const auto slider = [mixer](int id, int pos) {
        const HWND bar = GetDlgItem(mixer, id);
        SendMessageW(bar, TBM_SETPOS, TRUE, pos);
        SendMessageW(mixer, WM_HSCROLL, TB_THUMBPOSITION, reinterpret_cast<LPARAM>(bar));
    };
    float untouched = 0, level = 0;
    BOOL muted = FALSE, otherMute = FALSE;
    if (FAILED(witness->volume->GetMasterVolume(&untouched)) || FAILED(witness->volume->GetMute(&otherMute)))
        return Fail("reading the witness session");
    slider(IDC_SESSION_VOLUME, 37);
    SendDlgItemMessageW(mixer, IDC_MUTE, BM_CLICK, 0, 0);
    if (FAILED(target->volume->GetMasterVolume(&level)) || std::abs(level - .37f) > .001f ||
        FAILED(target->volume->GetMute(&muted)) || !muted) return Fail("session gain or mute not applied");
    UINT32 count = 0;
    if (FAILED(target->channels->GetChannelCount(&count))) return Fail("reading the channel count");
    if (count == 2) {
        float pair[2]{};
        slider(IDC_LEFT_TRIM, 24);
        slider(IDC_RIGHT_TRIM, 78);
        if (FAILED(target->channels->GetAllVolumes(2, pair)) || std::abs(pair[0] - .24f) > .001f ||
            std::abs(pair[1] - .78f) > .001f) return Fail("stereo levels not applied");
    } else if (IsWindowEnabled(GetDlgItem(mixer, IDC_LEFT_TRIM)) || IsWindowEnabled(GetDlgItem(mixer, IDC_RIGHT_TRIM)))
        return Fail("stereo sliders enabled on another layout");
    if (FAILED(witness->volume->GetMasterVolume(&level)) || level != untouched ||
        FAILED(witness->volume->GetMute(&muted)) || muted != otherMute) return Fail("witness session modified");
    if (FAILED(target->volume->SetMasterVolume(.62f, nullptr))) return Fail("external test volume");
    SendDlgItemMessageW(mixer, IDC_RESCAN, BM_CLICK, 0, 0);
    if (SendDlgItemMessageW(mixer, IDC_SESSION_VOLUME, TBM_GETPOS, 0, 0) != 62 ||
        IsDlgButtonChecked(mixer, IDC_MUTE) != BST_CHECKED) return Fail("session identity lost on refresh");
    if (!select(witness->name) ||
        SendDlgItemMessageW(mixer, IDC_SESSION_VOLUME, TBM_GETPOS, 0, 0) != std::lround(untouched * 100.f))
        return Fail("reading the second session");
    std::printf("WASAPI: volume=37%%, mute verified, %u channels, witness unchanged, reread=62%%.\n", count);
    return PlayerPlaysLocalFile(dlg);
}

// Sound settings only: per-output lists belong to the machine, not to named profiles.
bool SameScene(const Composition& a, const Composition& b) {
    return a.mode == b.mode && a.profile == b.profile && maximus_eq::words(a.sound) == maximus_eq::words(b.sound) &&
           a.scene3d == b.scene3d && a.preamps == b.preamps;
}

// True when the live settings of the Default profile are identical to the stored profile called Default: the studio
// keeps them mirrored, so every edit must reach both.
bool DefaultFollowsLive() {
    Composition live, mirror;
    return ReadComposition(live) == ERROR_SUCCESS && LoadComposition(kDefaultComposition, mirror) == ERROR_SUCCESS &&
           live == mirror;
}

// Reads the equalizer curve currently held by the graph control of the Sound page.
MaximusEqualizer Curve(HWND sound) {
    MaximusEqualizer eq{};
    SendDlgItemMessageW(sound, IDC_EQ_GRAPH, EQM_GETCURVE, 0, reinterpret_cast<LPARAM>(&eq));
    return eq;
}

// Drags the first band to the very top with the mouse, then raises the next one by 3 dB with the keyboard.
bool DragEqualizer(HWND sound) {
    HWND graph = GetDlgItem(sound, IDC_EQ_GRAPH);
    RECT r{};
    GetClientRect(graph, &r);
    const UINT dpi = GetDpiForWindow(graph);
    const int left = MulDiv(34, dpi, 96), top = MulDiv(18, dpi, 96), right = r.right - MulDiv(8, dpi, 96);
    const int bands = Curve(sound).bands;
    if (bands <= 0 || right <= left) return false;
    const int x = left + (right - left) / bands / 2;
    SendMessageW(graph, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, r.bottom / 2));
    SendMessageW(graph, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(x, top));
    SendMessageW(graph, WM_LBUTTONUP, 0, MAKELPARAM(x, top));
    SendMessageW(graph, WM_KEYDOWN, VK_RIGHT, 0);
    SendMessageW(graph, WM_KEYDOWN, VK_PRIOR, 0);
    const auto eq = Curve(sound);
    return GetCapture() != graph && eq.gain_tenths[0] == 120 && eq.gain_tenths[1] == 30;
}

// Resizes a page window in place (no move, no activation), the way the frame does when the window is resized.
bool ResizePage(HWND page, int width, int height) {
    return SetWindowPos(page, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
}

// Rectangle of a child control in the client coordinates of its page.
RECT RectIn(HWND page, int id) {
    RECT r{};
    GetWindowRect(GetDlgItem(page, id), &r);
    MapWindowPoints(nullptr, page, reinterpret_cast<POINT*>(&r), 2);
    return r;
}

// The graph grows with the page (1.5 x 1.4) and keeps hit-testing its whole new area, then the page returns to its size.
bool EqualizerFollowsPage(HWND sound) {
    HWND graph = GetDlgItem(sound, IDC_EQ_GRAPH);
    RECT window{}, before{}, after{}, restored{};
    GetWindowRect(sound, &window);
    GetClientRect(graph, &before);
    const int width = window.right - window.left, height = window.bottom - window.top;
    const int growX = width / 2, growY = height * 2 / 5;
    const MaximusEqualizer saved = Curve(sound);
    bool ok = saved.bands > 0 && ResizePage(sound, width + growX, height + growY);
    GetClientRect(graph, &after);
    ok = ok && after.right - before.right == growX && after.bottom - before.bottom == growY;
    if (ok) {
        // The last band lies in the strip that only exists after growing; the middle of the plot is 0 dB.
        const UINT dpi = GetDpiForWindow(graph);
        const int x = after.right - MulDiv(3, dpi, 96), top = MulDiv(18, dpi, 96), last = saved.bands - 1;
        SendMessageW(graph, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, after.bottom / 2));
        const int middle = Curve(sound).gain_tenths[last];
        SendMessageW(graph, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(x, top));
        SendMessageW(graph, WM_LBUTTONUP, 0, MAKELPARAM(x, top));
        ok = std::abs(middle) <= 10 && Curve(sound).gain_tenths[last] == 120 && GetCapture() != graph;
    }
    SendDlgItemMessageW(sound, IDC_EQ_GRAPH, EQM_SETCURVE, 0, reinterpret_cast<LPARAM>(&saved));
    SendMessageW(sound, WM_COMMAND, MAKEWPARAM(IDC_EQ_GRAPH, EQN_CHANGED), reinterpret_cast<LPARAM>(graph));
    ok = ResizePage(sound, width, height) && ok;
    GetClientRect(graph, &restored);
    return ok && restored.right == before.right && restored.bottom == before.bottom;
}

// Value labels stay at the right edge, the sliders share the extra width, each heading stays over its slider and the
// buttons stay at the bottom.
bool EffectsFollowPage(HWND effects) {
    RECT window{}, client{};
    GetWindowRect(effects, &window);
    const int width = window.right - window.left, height = window.bottom - window.top, last = MAXIMUS_FX_ECHO;
    const auto rightGap = [&](int id) {
        GetClientRect(effects, &client);
        return client.right - RectIn(effects, id).right;
    };
    const auto bottomGap = [&](int id) {
        GetClientRect(effects, &client);
        return client.bottom - RectIn(effects, id).bottom;
    };
    const RECT amount = RectIn(effects, IDC_FX_AMOUNT + last), color = RectIn(effects, IDC_FX_COLOR + last);
    const int valueGap = rightGap(IDC_FX_COLOR_VALUE + last), buttonGap = bottomGap(IDC_NEUTRAL);
    bool ok = ResizePage(effects, width + width / 2, height + height * 2 / 5);
    const RECT amountNow = RectIn(effects, IDC_FX_AMOUNT + last), colorNow = RectIn(effects, IDC_FX_COLOR + last);
    const RECT amountTitle = RectIn(effects, IDC_FX_AMOUNT_HEADING), colorTitle = RectIn(effects, IDC_FX_COLOR_HEADING);
    ok = ok && rightGap(IDC_FX_COLOR_VALUE + last) == valueGap && bottomGap(IDC_NEUTRAL) == buttonGap &&
         amountNow.right - amountNow.left > amount.right - amount.left + width / 5 &&
         colorNow.right - colorNow.left > color.right - color.left + width / 5 && amountNow.top > amount.top &&
         amountTitle.left == amountNow.left && amountTitle.right == amountNow.right && colorTitle.left == colorNow.left &&
         colorTitle.right == colorNow.right && RectIn(effects, IDC_FX_AMOUNT_VALUE + last).right <= colorNow.left;
    return ResizePage(effects, width, height) && ok;
}

// The per-output on/off switches (Maximus and spatial) are stored as lists of disabled endpoints and mirrored into the
// Default profile; deleting the stored values and restoring the default profile must bring the switches back, and
// re-enabling must empty the lists again, so a profile never resurrects a stale switch. The probe is a fake endpoint id.
bool EndpointSwitchesFollowDefault() {
    constexpr wchar_t probe[] = L"{ffffffff-0000-4000-8000-0000000000aa}";
    Composition mirror;
    Settings settings;
    const auto disabled = [&] {
        return ReadSettings(settings) == ERROR_SUCCESS && !IsMaximusEnabled(settings, probe) &&
               !IsSpatialEnabled(settings, probe);
    };
    bool ok = SetMaximusEnabled(probe, false) == ERROR_SUCCESS && SetSpatialEnabled(probe, false) == ERROR_SUCCESS &&
              LoadComposition(kDefaultComposition, mirror) == ERROR_SUCCESS && mirror.endpointsKnown &&
              mirror.disabledEndpoints.size() == 1 && mirror.spatialOffEndpoints.size() == 1 && DefaultFollowsLive() &&
              disabled();
    for (const wchar_t* value : {maximus_settings::kSoundValue, maximus_settings::kDisabledEndpointsValue,
                                 maximus_settings::kSpatialOffEndpointsValue})
        ok = ok && RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, value) == ERROR_SUCCESS;
    ok = ok && RestoreDefaultComposition() == ERROR_SUCCESS && disabled();
    ok = ok && SetMaximusEnabled(probe, true) == ERROR_SUCCESS && SetSpatialEnabled(probe, true) == ERROR_SUCCESS &&
         LoadComposition(kDefaultComposition, mirror) == ERROR_SUCCESS && mirror.disabledEndpoints.empty() &&
         mirror.spatialOffEndpoints.empty() && DefaultFollowsLive();
    return ok;
}

// Write-protected default profile (HKCU access denied): the settings are applied, but the studio shows no
// save confirmation and names the failure; once access is restored, the copy resumes.
bool DefaultSaveFailureReported(HWND dlg) {
    HWND sound = GetDlgItem(dlg, IDD_SOUND);
    const auto status = [&] {
        wchar_t text[256]{};
        GetDlgItemTextW(dlg, IDC_STATUS, text, ARRAYSIZE(text));
        return std::wstring(text);
    };
    const std::wstring path = std::wstring(L"Software\\MaximusAudio\\CompositionsV4\\") + kDefaultComposition;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, READ_CONTROL | WRITE_DAC, &key)) return Fail("default profile missing");
    DWORD size = 0;
    RegGetKeySecurity(key, DACL_SECURITY_INFORMATION, nullptr, &size);
    std::vector<BYTE> original(size);
    PSECURITY_DESCRIPTOR locked = nullptr;
    bool ok = size && RegGetKeySecurity(key, DACL_SECURITY_INFORMATION, original.data(), &size) == ERROR_SUCCESS &&
              ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(D;;0x6;;;WD)(A;;KA;;;WD)", SDDL_REVISION_1,
                                                                   &locked, nullptr);
    const LSTATUS locking = ok ? RegSetKeySecurity(key, DACL_SECURITY_INFORMATION, locked) : ERROR_SUCCESS;
    LocalFree(locked);
    if (ok && locking == ERROR_ACCESS_DENIED) {
        RegCloseKey(key);
        std::puts("Note: this registry view refuses key security changes; the write-protected default profile scenario "
                  "is skipped.");
        return true;
    }
    ok = ok && locking == ERROR_SUCCESS;
    Composition before, live, mirror;
    ok = ok && ReadComposition(before) == ERROR_SUCCESS;
    const DWORD wanted = before.profile == MAXIMUS_PROFILE_NIGHT ? MAXIMUS_PROFILE_CONCERT : MAXIMUS_PROFILE_NIGHT;
    if (ok) {
        SendDlgItemMessageW(sound, IDC_PROFILE, CB_SETCURSEL, wanted, 0);
        SendMessageW(sound, WM_COMMAND, MAKEWPARAM(IDC_PROFILE, CBN_SELCHANGE), reinterpret_cast<LPARAM>(GetDlgItem(sound, IDC_PROFILE)));
        SendMessageW(dlg, WM_COMMAND, IDOK, 0);
    }
    ok = ok && ReadComposition(live) == ERROR_SUCCESS && live.profile == wanted &&
         LoadComposition(kDefaultComposition, mirror) == ERROR_SUCCESS && mirror.profile == before.profile &&
         status() == Tr(L"Settings applied, but the Default profile wasn’t saved: access denied.");
    const bool restored = RegSetKeySecurity(key, DACL_SECURITY_INFORMATION, original.data()) == ERROR_SUCCESS;
    RegCloseKey(key);
    if (!ok || !restored) return Fail("default profile copy failure reported without a misleading confirmation");
    SendMessageW(dlg, WM_COMMAND, IDOK, 0);
    if (!DefaultFollowsLive() || status() != Tr(L"Settings saved automatically to the Default profile."))
        return Fail("resumption of the default profile copy");
    return true;
}

// Thumb drawn at the slider value (within half a thumb width), including for a negative range.
bool ThumbAtValue(HWND page, int id) {
    const HWND bar = GetDlgItem(page, id);
    RECT channel{}, thumb{};
    SendMessageW(bar, TBM_GETCHANNELRECT, 0, reinterpret_cast<LPARAM>(&channel));
    SendMessageW(bar, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&thumb));
    const int min = static_cast<int>(SendMessageW(bar, TBM_GETRANGEMIN, 0, 0));
    const int max = static_cast<int>(SendMessageW(bar, TBM_GETRANGEMAX, 0, 0));
    const int pos = static_cast<int>(SendMessageW(bar, TBM_GETPOS, 0, 0));
    const int half = (thumb.right - thumb.left) / 2;
    const int expected = channel.left + MulDiv(pos - min, channel.right - channel.left, max - min);
    return max > min && std::abs((thumb.left + thumb.right) / 2 - expected) <= half + 1;
}

// Answers Yes to the delete confirmation opened by the studio (modal box on the same thread).
void CALLBACK Confirm(HWND, UINT, UINT_PTR, DWORD) {
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM) -> BOOL {
        wchar_t type[16]{};
        GetClassNameW(window, type, ARRAYSIZE(type));
        if (wcscmp(type, L"#32770") || GetWindow(window, GW_OWNER) != active) return TRUE;
        PostMessageW(window, WM_COMMAND, IDYES, 0);
        return FALSE;
    }, 0);
}

// Fills the custom color dialog of the studio with RGB 12, 34, 56 and confirms it (modal box on the same thread).
void CALLBACK PickColor(HWND, UINT, UINT_PTR, DWORD) {
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM) -> BOOL {
        wchar_t type[16]{};
        GetClassNameW(window, type, ARRAYSIZE(type));
        if (wcscmp(type, L"#32770") || GetWindow(window, GW_OWNER) != active || !GetDlgItem(window, COLOR_RED)) return TRUE;
        SetDlgItemInt(window, COLOR_RED, 12, FALSE);
        SetDlgItemInt(window, COLOR_GREEN, 34, FALSE);
        SetDlgItemInt(window, COLOR_BLUE, 56, FALSE);
        PostMessageW(window, WM_COMMAND, IDOK, 0);
        return FALSE;
    }, 0);
}

// Visualizer page: the preview panel exists and is fully visible (no group frame clipping it), choosing a style is saved
// at once in HKCU, a custom color and the animation flag persist per style (registry value Palette9 holds a version, five
// colors and the animation flag), the color swatch is really painted, Reset restores the style colors, and the theme
// list (own colors, themes, Custom) applies a theme to one style or to all of them and recognizes edits as Custom.
bool VisualizerPage(HWND dlg) {
    SendMessageW(dlg, WM_COMMAND, IDD_VISUALIZER, 0);
    const HWND page = GetDlgItem(dlg, IDD_VISUALIZER);
    const HWND panel = GetDlgItem(page, IDC_VIS_PANEL);
    wchar_t type[64]{};
    if (!page || !IsWindowVisible(page) || !panel || !IsWindowVisible(panel) || !GetClassNameW(panel, type, ARRAYSIZE(type)) ||
        wcscmp(type, kVisualizerPanelClass) ||
        SendDlgItemMessageW(page, IDC_VIS_STYLE, CB_GETCOUNT, 0, 0) != static_cast<LRESULT>(VisualizerStyle::Count))
        return Fail("Visualizer page with preview and style list");
    RECT client{}, visible{};
    GetClientRect(panel, &client);
    HDC surface = GetDC(panel); // the group frame, higher in Z order, must not hide the preview
    const int clip = surface ? GetClipBox(surface, &visible) : ERROR;
    if (surface) ReleaseDC(panel, surface);
    if (clip != SIMPLEREGION || !EqualRect(&client, &visible)) return Fail("visualizer preview fully visible");
    const auto value = [](const wchar_t* name, void* data, DWORD size) {
        DWORD bytes = size;
        return RegGetValueW(HKEY_CURRENT_USER, L"Software\\MaximusAudio\\Visualizer", name, RRF_RT_ANY, nullptr, data, &bytes) ==
                   ERROR_SUCCESS && bytes == size;
    };
    const auto text = [page](int id) {
        wchar_t label[256]{};
        GetDlgItemTextW(page, id, label, ARRAYSIZE(label));
        return std::wstring(label);
    };
    SendDlgItemMessageW(page, IDC_VIS_STYLE, CB_SETCURSEL, static_cast<WPARAM>(VisualizerStyle::Bubbles), 0);
    SendMessageW(page, WM_COMMAND, MAKEWPARAM(IDC_VIS_STYLE, CBN_SELCHANGE), reinterpret_cast<LPARAM>(GetDlgItem(page, IDC_VIS_STYLE)));
    DWORD style = 0;
    if (!value(L"Style", &style, sizeof(style)) || style != static_cast<DWORD>(VisualizerStyle::Bubbles) ||
        IsWindowEnabled(GetDlgItem(page, IDC_VIS_PLACEMENT)) || text(IDC_VIS_HINT) != VisualizerStyleHint(VisualizerStyle::Bubbles))
        return Fail("visualizer style saved immediately, placement grayed out");
    const UINT_PTR picker = SetTimer(nullptr, 0, 50, PickColor);
    SendDlgItemMessageW(page, IDC_VIS_COLOR + VisualizerPalette::Accent, BM_CLICK, 0, 0);
    KillTimer(nullptr, picker);
    SendDlgItemMessageW(page, IDC_VIS_ANIMATED, BM_CLICK, 0, 0);
    const auto palette = CurrentVisualizerPalette(VisualizerStyle::Bubbles);
    DWORD stored[7]{}; // version, five colors, animation
    const bool saved = value(L"Palette9", stored, sizeof(stored));
    if (!saved || stored[1 + VisualizerPalette::Accent] != RGB(12, 34, 56) || stored[6] != 1 ||
        palette.colors[VisualizerPalette::Accent] != RGB(12, 34, 56) || !palette.animated ||
        text(IDC_VIS_COLOR + VisualizerPalette::Accent) != TrFormat(L"%ls: #%02X%02X%02X", Tr(L"Accent"), 12u, 34u, 56u))
        return Fail("chosen color and animation saved for the style");
    const HWND swatch = GetDlgItem(page, IDC_VIS_COLOR + VisualizerPalette::Accent);
    RECT r{};
    GetClientRect(swatch, &r);
    HDC screen = GetDC(swatch), dc = CreateCompatibleDC(screen);
    HBITMAP image = CreateCompatibleBitmap(screen, r.right, r.bottom);
    ReleaseDC(swatch, screen);
    auto old = SelectObject(dc, image);
    SendMessageW(swatch, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
    const COLORREF middle = GetPixel(dc, r.right / 2, r.bottom / 2), corner = GetPixel(dc, 0, 0);
    SelectObject(dc, old);
    DeleteObject(image);
    DeleteDC(dc);
    if (middle != RGB(12, 34, 56) || corner != RGB(86, 35, 135)) return Fail("color swatch drawn");
    SendDlgItemMessageW(page, IDC_VIS_RESET, BM_CLICK, 0, 0);
    if (value(L"Palette9", stored, sizeof(stored)) || !(CurrentVisualizerPalette(VisualizerStyle::Bubbles) ==
                                                         DefaultVisualizerPalette(VisualizerStyle::Bubbles)) ||
        IsDlgButtonChecked(page, IDC_VIS_ANIMATED) == BST_CHECKED)
        return Fail("original colors of the style");
    const auto& themes = VisualizerThemes();
    const int custom = 1 + static_cast<int>(themes.size());
    const HWND combo = GetDlgItem(page, IDC_VIS_THEME);
    const auto shown = [combo] { return static_cast<int>(SendMessageW(combo, CB_GETCURSEL, 0, 0)); };
    const auto choose = [&](int index) {
        SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        SendMessageW(page, WM_COMMAND, MAKEWPARAM(IDC_VIS_THEME, CBN_SELCHANGE), reinterpret_cast<LPARAM>(combo));
    };
    if (themes.size() < 8 || SendMessageW(combo, CB_GETCOUNT, 0, 0) != custom + 1 || shown() != 0)
        return Fail("theme list: the style's own colors, the themes, then Custom");
    choose(3);
    const auto themed = CurrentVisualizerPalette(VisualizerStyle::Bubbles);
    if (themed != themes[2].palette || shown() != 3 ||
        text(IDC_VIS_COLOR + VisualizerPalette::Accent) !=
            TrFormat(L"%ls: #%02X%02X%02X", Tr(L"Accent"), GetRValue(themes[2].palette.colors[VisualizerPalette::Accent]),
                     GetGValue(themes[2].palette.colors[VisualizerPalette::Accent]),
                     GetBValue(themes[2].palette.colors[VisualizerPalette::Accent])))
        return Fail("theme applied to the style and recognized by the list");
    SendDlgItemMessageW(page, IDC_VIS_ANIMATED, BM_CLICK, 0, 0);
    if (shown() != custom || !CurrentVisualizerPalette(VisualizerStyle::Bubbles).animated)
        return Fail("changed colors listed as Custom");
    choose(custom);
    if (shown() != custom || !CurrentVisualizerPalette(VisualizerStyle::Bubbles).animated)
        return Fail("choosing Custom keeps the colors");
    choose(2);
    SendDlgItemMessageW(page, IDC_VIS_THEME_ALL, BM_CLICK, 0, 0);
    DWORD first[7]{};
    for (int i = 0; i < static_cast<int>(VisualizerStyle::Count); ++i)
        if (CurrentVisualizerPalette(static_cast<VisualizerStyle>(i)) != themes[1].palette)
            return Fail("theme applied to every style");
    if (!value(L"Palette0", first, sizeof(first)) || first[1 + VisualizerPalette::Background] != themes[1].palette.colors[VisualizerPalette::Background])
        return Fail("theme saved for every style");
    choose(0);
    if (CurrentVisualizerPalette(VisualizerStyle::Bubbles) != DefaultVisualizerPalette(VisualizerStyle::Bubbles) ||
        CurrentVisualizerPalette(VisualizerStyle::Disco) != themes[1].palette)
        return Fail("own colors restored for the current style only");
    SendDlgItemMessageW(page, IDC_VIS_THEME_ALL, BM_CLICK, 0, 0);
    for (int i = 0; i < static_cast<int>(VisualizerStyle::Count); ++i)
        if (CurrentVisualizerPalette(static_cast<VisualizerStyle>(i)) != DefaultVisualizerPalette(static_cast<VisualizerStyle>(i)))
            return Fail("own colors restored for every style");
    if (value(L"Palette0", first, sizeof(first)) || shown() != 0) return Fail("saved colors removed with the own colors");
    return true;
}

// Pumps the thread messages (timers, Media Engine events) until `done` or the timeout.
template <typename Done>
bool PumpUntil(Done done, DWORD timeoutMs) {
    const ULONGLONG stop = GetTickCount64() + timeoutMs;
    while (!done() && GetTickCount64() < stop) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(20);
    }
    return done();
}

// Text of a dialog item, whatever its length.
std::wstring ItemText(HWND window, int id) {
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(GetDlgItem(window, id))) + 1, L'\0');
    text.resize(static_cast<size_t>(GetDlgItemTextW(window, id, text.data(), static_cast<int>(text.size()))));
    return text;
}

// The floating visualizer overlay of this thread: a visible, topmost, resizable tool window; null when there is none.
HWND FloatingVisualizer() {
    HWND found = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM param) -> BOOL {
        const LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE), style = GetWindowLongPtrW(window, GWL_STYLE);
        if (!IsWindowVisible(window) || !(ex & WS_EX_TOPMOST) || !(ex & WS_EX_TOOLWINDOW) || !(style & WS_THICKFRAME)) return TRUE;
        *reinterpret_cast<HWND*>(param) = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&found));
    return found;
}

// Writes a stereo 48 kHz 16 bit PCM WAV file of silence, so that the Player has a real local file to open offline.
bool WriteSilentWave(const std::filesystem::path& file, int seconds) {
    const DWORD data = 48000u * 4u * static_cast<DWORD>(seconds), riff = 36 + data;
    const WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    std::ofstream out(file, std::ios::binary);
    out.write("RIFF", 4).write(reinterpret_cast<const char*>(&riff), 4).write("WAVEfmt ", 8);
    const DWORD formatSize = 16;
    out.write(reinterpret_cast<const char*>(&formatSize), 4).write(reinterpret_cast<const char*>(&format), 16);
    out.write("data", 4).write(reinterpret_cast<const char*>(&data), 4);
    const std::vector<char> silence(data, 0);
    out.write(silence.data(), static_cast<std::streamsize>(silence.size()));
    return static_cast<bool>(out);
}

// Runs with --mixer-session: Media Foundation and MMDevice read their components from the real HKLM.
// Opens a 3 s silent WAV from the address box: the Player must report Playing, enable Stop, show a time ending at 0:03,
// pass the track to the karaoke module as the Player timing source, and return to Stopped with an empty time on Stop.
bool PlayerPlaysLocalFile(HWND dlg) {
    SendMessageW(dlg, WM_COMMAND, IDD_PLAYER, 0);
    const HWND player = GetDlgItem(dlg, IDD_PLAYER);
    const std::wstring title = L"maximus-player-test-" + std::to_wstring(GetCurrentProcessId());
    const std::filesystem::path file = std::filesystem::temp_directory_path() / (title + L".wav");
    if (!WriteSilentWave(file, 3)) return Fail("player test audio file");
    const HWND url = GetDlgItem(player, IDC_PLAYER_URL);
    SetWindowTextW(url, file.c_str());
    SetFocus(url);
    SendMessageW(dlg, WM_COMMAND, IDOK, 0);
    const std::wstring playing = TrFormat(L"Playing: %ls", title.c_str());
    karaoke::Snapshot snapshot;
    const bool played = PumpUntil([&] { return ItemText(player, IDC_PLAYER_STATUS) == playing; }, 8000) &&
                        !IsWindowEnabled(GetDlgItem(player, IDC_PLAYER_RECORD)) &&
                        IsWindowEnabled(GetDlgItem(player, IDC_PLAYER_STOP)) &&
                        PumpUntil([&] {
                            snapshot = {};
                            karaoke::Read(snapshot);
                            return snapshot.mediaSource == karaoke::Timing::Player && snapshot.media.title == title;
                        }, 3000) &&
                        PumpUntil([&] { return ItemText(player, IDC_PLAYER_TIME).ends_with(L" / 0:03"); }, 3000);
    const std::wstring status = ItemText(player, IDC_PLAYER_STATUS), time = ItemText(player, IDC_PLAYER_TIME);
    SendDlgItemMessageW(player, IDC_PLAYER_STOP, BM_CLICK, 0, 0);
    const bool stopped = ItemText(player, IDC_PLAYER_STATUS) == Tr(L"Stopped.") && !IsWindowEnabled(GetDlgItem(player, IDC_PLAYER_STOP)) &&
                         ItemText(player, IDC_PLAYER_TIME).empty();
    std::error_code ignored;
    std::filesystem::remove(file, ignored);
    if (!played) {
        std::fprintf(stderr, "Player: state \"%ls\", time \"%ls\".\n", status.c_str(), time.c_str());
        return Fail("playing a local file, displayed time and track reported to karaoke");
    }
    if (!stopped) return Fail("player stop");
    std::printf("Player: 3 s WAV file played by Media Engine, time \"%ls\", track passed to karaoke, stop verified.\n",
                time.c_str());
    return true;
}

// ---------------------------------------------------------------- Player: search with the sites stood in for
// SoundCloud, Twitch and YouTube answer from here, so the search runs for real (threads, typing delay, stale answers)
// without anything leaving the machine.
struct FakeWeb {
    std::atomic<int> calls{0}, pages{0}, searches{0}, unauthorized{0}, inFlight{0}, tvRequests{0}, streams{0};
    std::atomic<int> radioSong{0}, radioRequests{0}, lyricRequests{0}; // radioSong: 0 no titles, 1 to 3 a song, -1 unreachable
    std::atomic<int> catalogRequests{0};
    std::atomic<bool> empty{false}, down{false};
} fakeWeb;
constexpr HRESULT kCannotConnect = HRESULT_FROM_WIN32(12029); // ERROR_WINHTTP_CANNOT_CONNECT

// Text between the first occurrence of from and the next occurrence of to (empty when from is absent).
std::string Between(std::string_view text, std::string_view from, std::string_view to) {
    const size_t start = text.find(from);
    if (start == std::string_view::npos) return {};
    const size_t end = text.find(to, start + from.size());
    return std::string(text.substr(start + from.size(), end == std::string_view::npos ? end : end - start - from.size()));
}

// A SoundCloud style JSON result: an audio track of 185 s that the site allows to stream.
std::string FakeTrack(const std::string& title, const std::string& slug) {
    return R"json({"kind":"track","title":")json" + title + R"json(","duration":185000,"streamable":true,"policy":"ALLOW",)json"
           R"json("permalink_url":"https://soundcloud.com/artist-a/)json" + slug + R"json(","user":{"username":"Artist A"}})json";
}

// A Free-TV list: the header carries the guide address, the markers Ⓖ geo-blocked, Ⓨ YouTube, Ⓓ Dailymotion and Ⓢ SD follow
// the titles; the list of every country has one group per country, the list of a country only its own.
std::string FakeTvList(bool everyCountry) {
    const std::wstring other = everyCountry ? L"Otherland" : L"Testland";
    return net::WideToUtf8(
        L"#EXTM3U x-tvg-url=\"https://epg.invalid/guide.xml\"\r\n"
        L"#EXTINF:-1 tvg-name=\"One\" tvg-id=\"One.xx\" tvg-country=\"XX\" group-title=\"Testland\",One \u24BC\r\n"
        L"https://tv.invalid/one.m3u8\r\n"
        L"#EXTINF:-1 tvg-name=\"Two\" group-title=\"Testland\",Two \u24CE\r\n"
        L"https://www.youtube.com/c/two/live\r\n"
        L"#EXTINF:-1 tvg-name=\"Three\" group-title=\"" + other + L"\",Three \u24B9\u24BC \u24C8\r\n"
        L"https://www.dailymotion.com/video/x3b68jn\r\n");
}

// The iptv-org list of every country: One again (same link over http, host in capitals) and under another name, one
// channel by category for the others; Five is missing, Six needs a DRM key, Seven is a web page, Eight is AES-128.
std::string FakeIptvOrgCountry() {
    return "#EXTM3U\n"
           "#EXTINF:-1 tvg-id=\"One.xx\" group-title=\"News;Weather\",One (720p)\nhttp://TV.INVALID/one.m3u8\n"
           "#EXTINF:-1 group-title=\"General\",ONE HD [Geo-blocked]\nhttps://tv.invalid/one-hd.ts\n"
           "#EXTINF:-1 group-title=\"Movies\",Four (1080p) [Not 24/7]\nhttps://tv.invalid/four.m3u8\n"
           "#EXTINF:-1 group-title=\"Undefined\",Five\nhttps://tv.invalid/five.m3u8\n"
           "#EXTINF:-1 group-title=\"News\",Six\nhttps://tv.invalid/six.m3u8\n"
           "#EXTINF:-1 group-title=\"News\",Seven\nhttps://tv.invalid/seven.html\n"
           "#EXTINF:-1 group-title=\"Kids;Undefined\",Eight\nhttps://tv.invalid/eight.m3u8\n";
}

// The iptv-org English list: a music channel, a news channel and the Free-TV concert under another name.
std::string FakeIptvOrgEnglish() {
    return "#EXTM3U\n"
           "#EXTINF:-1 group-title=\"Music\",Hits (1080p)\nhttps://tv.invalid/hits.ts\n"
           "#EXTINF:-1 group-title=\"News\",Daily\nhttps://tv.invalid/daily.ts\n"
           "#EXTINF:-1 group-title=\"Entertainment;Music\",Concert HD\nhttps://tv.invalid/concert2.ts\n";
}

// Three MPEG transport stream packets (188 bytes each, sync byte 0x47): the smallest body that the link probe accepts as
// a live TS stream.
std::string FakeTransportStream() {
    std::string packets;
    for (int i = 0; i < 3; ++i) {
        std::string packet(188, '\xFF');
        packet.replace(0, 4, "\x47\x40\x00\x10", 4);
        packets += packet;
    }
    return packets;
}

// Streams of the repair scenarios of the IPTV update: an http link that only exists over https, a master playlist whose
// first variant is dead and second is good, and plain segments; every other address cannot be reached.
HRESULT FakeIptvReproStream(const net::HttpRequest& request, net::HttpResult& result) {
    const std::string url = net::WideToUtf8(request.url);
    result.finalUrl = request.url;
    if (url == "http://repro.invalid/alternative.ts" || url == "https://repro.invalid/variant-dead.m3u8") {
        result.status = 404;
        return S_OK;
    }
    result.status = 200;
    if (url == "https://repro.invalid/alternative.ts" || url == "https://repro.invalid/nfc-one.ts" ||
        url == "https://repro.invalid/nfc-two.ts" || url == "https://repro.invalid/segment.ts")
        result.body = FakeTransportStream();
    else if (url == "https://repro.invalid/master.m3u8")
        result.body = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=100\nvariant-dead.m3u8\n#EXT-X-STREAM-INF:BANDWIDTH=200\nvariant-good.m3u8\n";
    else if (url == "https://repro.invalid/variant-good.m3u8")
        result.body = "#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6,\nsegment.ts\n";
    else
        return kCannotConnect;
    return S_OK;
}

// The channels of the fake lists, as an update reads them.
HRESULT FakeStream(const net::HttpRequest& request, net::HttpResult& result) {
    ++fakeWeb.streams;
    const std::string url = net::WideToUtf8(request.url);
    const size_t host = url.find("://") == std::string::npos ? 0 : url.find("://") + 3;
    const size_t slash = url.find('/', host);
    const std::string path = slash == std::string::npos ? std::string() : url.substr(slash + 1);
    result.status = 200;
    result.finalUrl = request.url;
    if (path == "one.m3u8") result.body = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=800000\none/low.m3u8\n";
    else if (path == "one/low.m3u8" || path == "music.m3u8")
        result.body = "#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6,\nseg1.ts\n#EXTINF:6,\nseg2.ts\n";
    else if (path == "four.m3u8") result.body = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXT-X-MAP:URI=\"init.mp4\"\n#EXTINF:4,\nfour/1.m4s\n";
    else if (path == "four/1.m4s") result.body = std::string("\0\0\0\x18styp", 8) + "msdh\0\0\0\0msdhmsix";
    else if (path == "six.m3u8")
        result.body = "#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"skd://key\",KEYFORMAT=\"com.apple.streamingkeydelivery\"\n"
                      "#EXTINF:6,\nsix.ts\n";
    else if (path == "seven.html") result.body = "<!DOCTYPE html><html><body>Live soon</body></html>";
    else if (path == "eight.m3u8") result.body = "#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXT-X-KEY:METHOD=AES-128,URI=\"key.bin\"\n#EXTINF:6,\neight.aac\n";
    else if (path == "eight.aac") result.body = "\x8F\x12\x9A\x03\xC4\x77\x01\xEE\x5B\x90\x2D\xAF\x11\x08\xF3\x6C";
    else if (path.ends_with(".ts")) {
        if (path == "slow.ts") Sleep(1500);
        result.body = FakeTransportStream();
    } else result.status = 404;
    return S_OK;
}

// A UPnP/DLNA media server that lives in memory: the ContentDirectory commands Browse, Search and GetSearchCapabilities
// over the fake transport. Container 3 answers with a UPnP error; containers 9 and 10 hold 450 and 6000 tracks, to read
// them page after page.
struct MediaNode {
    std::string parent, id;
    char kind; // 'c' container, 'a' audio, 'v' video, 'i' image, 'r' audio that is not served over HTTP
    std::string title, artist, album, file, mime, length;
};

const std::vector<MediaNode>& MediaTree() {
    static const std::vector<MediaNode> tree = {
        {"0", "r1", 'a', "Root track", "Root Artist", "", "root.mp3", "audio/mpeg", "0:00:42"},
        {"0", "1", 'c', "Albums", "", "", "", "", ""},
        {"0", "2", 'c', "Empty", "", "", "", "", ""},
        {"0", "3", 'c', "Broken", "", "", "", "", ""},
        {"1", "a1", 'a', "Song A", "Artist A", "Blue", "a1.mp3", "audio/mpeg", "0:03:25.000"},
        {"1", "a2", 'a', "Rock & Roll", "Artist B", "", "rock roll.mp3", "audio/flac", ""},
        {"1", "v1", 'v', "Clip", "", "", "clip.mp4", "video/mp4", "1:02:03"},
        {"1", "i1", 'i', "Cover", "", "", "cover.jpg", "image/jpeg", ""},
        {"1", "p1", 'r', "Stream only", "", "", "", "audio/mpeg", ""},
        {"1", "1.1", 'c', "Blue", "", "", "", "", ""},
        {"1.1", "b1", 'a', "Blue Song", "Artist A", "Blue", "b1.mp3", "audio/mpeg", ""},
    };
    return tree;
}

// Escapes the XML special characters of a UTF-8 string for the fake SOAP replies.
std::string XmlEscaped(std::string_view text) { return net::WideToUtf8(cast::XmlEscape(net::Utf8ToWide(text))); }

// The DIDL-Lite element of one object: a container, or an item with artist, album, class, resource and duration. Kind r
// gets an RTSP resource, which the Player cannot play over HTTP.
std::string MediaDidl(const MediaNode& node) {
    const std::string common = " id=\"" + node.id + "\" parentID=\"" + node.parent + "\" restricted=\"1\"><dc:title>" +
                               XmlEscaped(node.title) + "</dc:title>";
    if (node.kind == 'c') return "<container" + common + "<upnp:class>object.container.storageFolder</upnp:class></container>";
    std::string item = "<item" + common;
    if (!node.artist.empty()) item += "<upnp:artist>" + XmlEscaped(node.artist) + "</upnp:artist>";
    if (!node.album.empty()) item += "<upnp:album>" + XmlEscaped(node.album) + "</upnp:album>";
    item += std::string("<upnp:class>") +
            (node.kind == 'v' ? "object.item.videoItem" : node.kind == 'i' ? "object.item.imageItem.photo" : "object.item.audioItem.musicTrack") +
            "</upnp:class>";
    if (node.kind == 'r') return item + "<res protocolInfo=\"rtsp-rtp-udp:*:audio/mpeg:*\">rtsp://media.invalid/live</res></item>";
    return item + "<res protocolInfo=\"http-get:*:" + node.mime + ":DLNA.ORG_OP=01\"" +
           (node.length.empty() ? std::string() : " duration=\"" + node.length + "\"") + ">http://media.invalid:8200/media/" + node.file +
           "</res></item>";
}

// Wraps the arguments of a UPnP action response in its SOAP envelope.
std::string SoapReply(const std::string& service, const std::string& action, const std::string& arguments) {
    return "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
           "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + action + "Response xmlns:u=\"" + service + "\">" +
           arguments + "</u:" + action + "Response></s:Body></s:Envelope>";
}

// Counters and switches of the fake media server: the tests read them to prove how many requests the Player made and set
// them to make the server misbehave (search failing, no search capability, unescaped result, unknown total).
struct FakeMedia {
    std::atomic<int> browses{0}, searches{0}, capabilities{0}, discoveries{0}, inFlight{0};
    // 0: Search by title, artist, album and class; 1: the Search command fails; 2: no search capability; 3: as 0 without the class.
    std::atomic<int> searchMode{0};
    std::atomic<bool> rawResult{false};    // the DIDL-Lite document is not escaped inside <Result>
    std::atomic<bool> unknownTotal{false}; // TotalMatches is 0: the server does not say how many objects match
    std::atomic<bool> serverUp{false}, driveUp{false}; // what the discovery finds
    std::wstring driveRoot;                             // folder of the mapped drive, set before the first discovery
    std::mutex guard;
    std::string container, criteria; // of the last Search command
} fakeMedia;

// The page of `nodes` a Browse or Search command asks for; the DIDL-Lite document is escaped inside <Result> as UPnP says,
// unless the test wants a server that does not.
std::string MediaPage(const std::string& service, const std::string& action, const std::vector<MediaNode>& nodes, size_t start, size_t count) {
    const size_t first = std::min(start, nodes.size()), end = count ? std::min(nodes.size(), first + count) : nodes.size();
    std::string didl = "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
                       "xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\">";
    for (size_t i = first; i < end; ++i) didl += MediaDidl(nodes[i]);
    didl += "</DIDL-Lite>";
    return SoapReply(service, action,
                     "<Result>" + (fakeMedia.rawResult ? didl : XmlEscaped(didl)) + "</Result><NumberReturned>" + std::to_string(end - first) +
                         "</NumberReturned><TotalMatches>" + std::to_string(fakeMedia.unknownTotal ? 0 : nodes.size()) + "</TotalMatches><UpdateID>1</UpdateID>");
}

// The direct children of a container of the fake server (containers 9 and 10 are generated: 450 and 6000 tracks).
std::vector<MediaNode> MediaChildren(const std::string& container) {
    std::vector<MediaNode> nodes;
    if (container == "9" || container == "10") {
        for (int i = 1; i <= (container == "9" ? 450 : 6000); ++i) {
            const std::string number = std::to_string(i);
            nodes.push_back({container, "t" + container + "-" + number, 'a', "Track " + number, "", "", "t" + number + ".mp3", "audio/mpeg", ""});
        }
        return nodes;
    }
    for (const MediaNode& node : MediaTree())
        if (node.parent == container) nodes.push_back(node);
    return nodes;
}

// What a server returns for a Search command: the objects below `container` that hold every quoted word, only audio and
// video when the criteria ask for the class.
std::vector<MediaNode> MediaMatches(const std::string& container, const std::string& criteria) {
    const auto lower = [](std::string text) {
        for (char& c : text)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        return text;
    };
    std::vector<std::string> words;
    for (size_t at = criteria.find("contains \""); at != std::string::npos;) {
        std::string word;
        size_t i = at + 10;
        for (; i < criteria.size() && criteria[i] != '"'; ++i) {
            if (criteria[i] == '\\' && i + 1 < criteria.size()) ++i;
            word += criteria[i];
        }
        words.push_back(lower(word));
        const size_t group = criteria.find(')', i);
        at = group == std::string::npos ? group : criteria.find("contains \"", group);
    }
    const bool mediaOnly = criteria.find("upnp:class derivedfrom") != std::string::npos;
    const std::vector<MediaNode>& tree = MediaTree();
    const auto inside = [&](const MediaNode& node) {
        if (container == "0") return true;
        for (std::string id = node.parent; id != "0";) {
            if (id == container) return true;
            const auto up = std::find_if(tree.begin(), tree.end(), [&](const MediaNode& other) { return other.id == id; });
            if (up == tree.end()) return false;
            id = up->parent;
        }
        return false;
    };
    std::vector<MediaNode> found;
    for (const MediaNode& node : tree) {
        if (!inside(node) || (mediaOnly && (node.kind == 'c' || node.kind == 'i'))) continue;
        const std::string text = lower(node.title + " " + node.artist + " " + node.album);
        if (std::all_of(words.begin(), words.end(), [&](const std::string& word) { return text.find(word) != std::string::npos; }))
            found.push_back(node);
    }
    return found;
}

// The HTTP transport of the fake media server (POST to its control address): answers GetSearchCapabilities, Browse and
// Search like a ContentDirectory service, checks the arguments the Player must send (Filter star, BrowseDirectChildren),
// and answers with a UPnP error otherwise: 701 for container 3, 708 when searching is set to fail.
HRESULT FakeMediaTransport(const net::HttpRequest& request, net::HttpResult& result) {
    const std::string action = Between(net::WideToUtf8(request.headers), "SOAPACTION: \"", "\"");
    const size_t hash = action.find('#');
    if (request.method != L"POST" || request.url != L"http://media.invalid:8200/ctl" || hash == std::string::npos) {
        result.status = 404;
        return S_OK;
    }
    const std::string service = action.substr(0, hash), name = action.substr(hash + 1);
    const std::wstring body = net::Utf8ToWide(request.body);
    const auto argument = [&](const wchar_t* tag) { return net::WideToUtf8(cast::XmlText(body, tag)); };
    const auto fault = [&](int code, const std::string& description) {
        result.status = 500;
        result.body = "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                      "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><s:Fault><faultcode>s:Client</faultcode>"
                      "<faultstring>UPnPError</faultstring><detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>" +
                      std::to_string(code) + "</errorCode><errorDescription>" + description +
                      "</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>";
        return S_OK;
    };
    if (service != "urn:schemas-upnp-org:service:ContentDirectory:1") return fault(401, "Invalid Action");
    if (name == "GetSearchCapabilities") {
        ++fakeMedia.capabilities;
        static constexpr const char* capabilities[] = {"dc:title,upnp:artist,upnp:album,upnp:class", "dc:title,upnp:artist,upnp:album,upnp:class", "",
                                                       "dc:title,upnp:artist,upnp:album"};
        result.body = SoapReply(service, name, std::string("<SearchCaps>") + capabilities[fakeMedia.searchMode] + "</SearchCaps>");
        return S_OK;
    }
    if (name != "Browse" && name != "Search") return fault(401, "Invalid Action");
    const bool search = name == "Search";
    const std::string container = argument(search ? L"ContainerID" : L"ObjectID");
    const size_t start = std::strtoul(argument(L"StartingIndex").c_str(), nullptr, 10), count = std::strtoul(argument(L"RequestedCount").c_str(), nullptr, 10);
    if (argument(L"Filter") != "*" || (!search && argument(L"BrowseFlag") != "BrowseDirectChildren")) return fault(402, "Invalid Args");
    if (!search) {
        ++fakeMedia.browses;
        if (container == "3") return fault(701, "No such object");
        result.body = MediaPage(service, name, MediaChildren(container), start, count);
        return S_OK;
    }
    ++fakeMedia.searches;
    {
        const std::scoped_lock hold(fakeMedia.guard);
        fakeMedia.container = container;
        fakeMedia.criteria = argument(L"SearchCriteria");
    }
    if (fakeMedia.searchMode == 1) return fault(708, "Unsupported or invalid search criteria");
    result.body = MediaPage(service, name, MediaMatches(container, argument(L"SearchCriteria")), start, count);
    return S_OK;
}

// The UPnP server that the fake discovery reports.
netmedia::Server FakeNas() {
    return {.kind = netmedia::Kind::Upnp, .name = L"Living room NAS", .id = L"uuid:fake-nas", .control = L"http://media.invalid:8200/ctl",
            .service = L"urn:schemas-upnp-org:service:ContentDirectory:1", .location = L"http://media.invalid:8200/desc.xml"};
}

// Discovery stand-in: reports the UPnP server and the mapped drive only when the test has switched them on.
std::vector<netmedia::Server> FakeDiscovery(netmedia::Kind kind, std::wstring&) {
    ++fakeMedia.inFlight;
    ++fakeMedia.discoveries;
    std::vector<netmedia::Server> found;
    if (kind == netmedia::Kind::Upnp && fakeMedia.serverUp) found.push_back(FakeNas());
    if (kind == netmedia::Kind::Windows && fakeMedia.driveUp)
        found.push_back({.kind = netmedia::Kind::Windows, .name = L"Z: (\\\\nas\\music)", .id = fakeMedia.driveRoot, .mapped = true});
    --fakeMedia.inFlight;
    return found;
}

// While alive, the Network source finds the servers the test says instead of looking at the network.
struct FakeDiscoveryScope {
    FakeDiscoveryScope() { netmedia::SetDiscovery(FakeDiscovery); }
    ~FakeDiscoveryScope() {
        PumpUntil([] { return fakeMedia.inFlight == 0; }, 3000);
        netmedia::SetDiscovery(nullptr);
    }
};

// Folders and files for the Windows side of the Network source.
struct NetworkTree {
    std::filesystem::path root = std::filesystem::absolute(L"maximus-net-" + std::to_wstring(GetCurrentProcessId()));
    NetworkTree() {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        std::filesystem::create_directories(root / L"Albums" / L"Blue", ignored);
        std::filesystem::create_directories(root / L"Empty", ignored);
        for (const wchar_t* file : {L"Albums\\Blue\\blue song.mp3", L"Albums\\first.flac", L"Intro.mp3", L"Zed.txt", L"hidden.mp3"})
            std::ofstream(root / file) << "x";
        SetFileAttributesW((root / L"hidden.mp3").c_str(), FILE_ATTRIBUTE_HIDDEN);
    }
    ~NetworkTree() {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
};

// The one HTTP transport that stands in for every site the studio talks to: SoundCloud (client id scraped from the home
// page, charts, search, 401 once or twice on demand), Twitch GraphQL, YouTube search, the open catalogs (iTunes
// podcasts, Audius, Internet Archive), the Free-TV and iptv-org lists, the stream probes, ICY radio titles, LRCLIB lyrics
// and the fake media server. Counters in fakeWeb record what was asked; down makes everything unreachable and empty
// makes searches return nothing. Unknown addresses are unreachable, so a stray request fails loudly instead of leaving
// the machine.
HRESULT FakeWebTransport(const net::HttpRequest& request, net::HttpResult& result) {
    struct Busy {
        Busy() { ++fakeWeb.inFlight; }
        ~Busy() { --fakeWeb.inFlight; }
    } busy;
    ++fakeWeb.calls;
    if (fakeWeb.down) return kCannotConnect;
    const std::string url = net::WideToUtf8(request.url);
    const auto is = [&](std::string_view prefix) { return url.starts_with(prefix); };
    result.status = 200;
    if (is("http://media.invalid:8200/")) return FakeMediaTransport(request, result);
    if (is("http://repro.invalid/") || is("https://repro.invalid/")) return FakeIptvReproStream(request, result);
    if (url == "https://soundcloud.com/") {
        ++fakeWeb.pages;
        result.body = R"json(<script>window.__sc_hydration = [{"hydratable":"apiClient","data":{"id":"FakeSoundCloudClient0123456789","isExpiring":true}}];</script>)json";
    } else if (url == "https://www.twitch.tv/") {
        ++fakeWeb.pages;
        result.body = R"json(<script>var config={clientId="fakeTwitchClientId0123456789",lang:"en"}</script>)json";
    } else if (is("https://api-v2.soundcloud.com/charts?") || is("https://api-v2.soundcloud.com/search/tracks?")) {
        const bool search = is("https://api-v2.soundcloud.com/search");
        const std::string query = search ? Between(url, "?q=", "&") : std::string();
        if (search) ++fakeWeb.searches;
        if (query == "slowone") Sleep(700);
        if (url.find("&client_id=FakeSoundCloudClient0123456789") == std::string::npos || (search && fakeWeb.unauthorized > 0)) {
            if (search && fakeWeb.unauthorized > 0) --fakeWeb.unauthorized;
            result.status = 401;
        } else if (!search) {
            result.body = R"json({"kind":"trending","collection":[{"track":)json" + FakeTrack("Trending one", "trending-one") +
                          R"json(,"score":0.9},{"track":)json" + FakeTrack("Trending two", "trending-two") + R"json(,"score":0.5}]})json";
        } else if (fakeWeb.empty) {
            result.body = R"({"collection":[]})";
        } else {
            result.body = R"json({"collection":[)json" + FakeTrack("Found " + query, "found-" + query) + "," +
                          FakeTrack("Other " + query, "other-" + query) + "]}";
        }
    } else if (url == "https://gql.twitch.tv/gql" && request.method == L"POST") {
        if (request.headers.find(L"Client-Id: fakeTwitchClientId0123456789\r\n") == std::wstring::npos) {
            result.status = 400;
            result.body = R"({"error":"Bad Request","status":400,"message":"The Client-ID header is invalid"})";
        } else if (request.body.find("streams(first") != std::string::npos) {
            result.body = R"json({"data":{"streams":{"edges":[
                {"node":{"id":"1","title":"Speedrun","viewersCount":5000,"broadcaster":{"login":"runnerone","displayName":"RunnerOne"},"game":{"name":"Chess"}}},
                {"node":{"id":"2","title":"Evening chat","viewersCount":900,"broadcaster":{"login":"talker","displayName":"Talker"},"game":{"name":"Just Chatting"}}}]}}})json";
        } else if (request.body.find("searchFor") != std::string::npos) {
            ++fakeWeb.searches;
            result.body = R"json({"data":{"searchFor":{"channels":{"items":[{"id":"7","login":"ambientstream","displayName":"Found )json" +
                          Between(request.body, R"json("variables":{"q":")json", "\"") +
                          R"json(","broadcastSettings":{"title":"Calm"},"stream":{"game":{"name":"Music"}}}]}}}})json";
        } else return kCannotConnect;
    } else if (is("https://www.youtube.com/youtubei/v1/search")) {
        ++fakeWeb.searches;
        result.body = R"json({"contents":{"videoRenderer":{"videoId":"abcdefghijk","title":{"runs":[{"text":"Found )json" +
                      Between(request.body, R"json("query":")json", "\"") +
                      R"json("}]},"ownerText":{"runs":[{"text":"A channel"}]},"lengthText":{"simpleText":"3:33"}}}})json";
    } else if (is("https://itunes.apple.com/search?") || is("https://api.audius.co/v1/tracks/") || is("https://archive.org/")) {
        // Open catalogs: answers for "dua lipa" only, empty answers for anything else.
        ++fakeWeb.catalogRequests;
        if (url == "https://itunes.apple.com/search?media=podcast&entity=podcastEpisode&limit=25&term=dua%20lipa")
            result.body = R"json({"resultCount":2,"results":[
                {"wrapperType":"podcastEpisode","trackId":1,"trackName":"Dua Lipa: “Radical Optimism” ✨","collectionName":"At Your Service","episodeUrl":"https://podcast.invalid/dua.mp3","trackViewUrl":"https://podcasts.apple.com/us/podcast/x/id1?i=1","trackTimeMillis":2722000,"releaseDate":"2024-05-03T07:00:00Z"},
                {"wrapperType":"podcastEpisode","trackId":2,"trackName":"デュア・リパ特集 🎧","collectionName":"J-POP ラジオ","episodeUrl":"https://podcast.invalid/jp.m4a","releaseDate":"2023-11-20T09:30:00Z"}]})json";
        else if (is("https://itunes.apple.com/search?")) result.body = R"({"resultCount":0,"results":[]})";
        else if (is("https://api.audius.co/v1/tracks/trending?"))
            result.body = R"json({"data":[{"id":"Tr3nd","title":"Trending ★","duration":61,"permalink":"/a/trending","user":{"name":"Ａｒｔｉｓｔ"}}]})json";
        else if (is("https://api.audius.co/v1/tracks/search?query=dua%20lipa&"))
            result.body = R"json({"data":[{"id":"D7KyD","title":"Dua Lipa – Levitating (Remix) 🚀","duration":203,"genre":"Electronic","permalink":"/djnova/levitating","user":{"name":"DJ Nová"}},
                {"id":"gAt3d","title":"Gated","access":{"stream":false}}]})json";
        else if (is("https://archive.org/advancedsearch.php?q=%28title%3A%28dua%20lipa%29"))
            result.body = R"json({"response":{"numFound":2,"docs":[{"identifier":"empty-item","title":"Dua Lipa - Don’t Start Now","creator":"Dua Lipa","mediatype":"audio","year":"2020"},
                {"identifier":"glastonbury-2024-dua-lipa","title":["Glastonbury 2024 – Dua Lipa 🎤"],"creator":["BBC"],"mediatype":"movies","year":2024}]}})json";
        else if (url == "https://archive.org/metadata/empty-item") result.body = R"({"files":[{"name":"cover.jpg","format":"JPEG"}]})";
        else if (is("https://archive.org/metadata/")) return kCannotConnect;
        else result.body = R"({"data":[],"response":{"docs":[]}})";
    } else if (is("https://raw.githubusercontent.com/Free-TV/IPTV/master/")) {
        ++fakeWeb.tvRequests;
        result.finalUrl = request.url;
        if (url == "https://raw.githubusercontent.com/Free-TV/IPTV/master/playlists/playlist_zz_music_en.m3u8")
            result.body = fakeWeb.empty ? "<html>Unavailable</html>" : "#EXTM3U\n#EXTINF:-1,Concert\nhttps://tv.invalid/music.m3u8\n";
        else result.body = FakeTvList(url == "https://raw.githubusercontent.com/Free-TV/IPTV/master/playlist.m3u8");
    } else if (is("https://iptv-org.github.io/iptv/")) {
        ++fakeWeb.tvRequests;
        result.finalUrl = request.url;
        if (is("https://iptv-org.github.io/iptv/countries/")) result.body = FakeIptvOrgCountry();
        else if (url == "https://iptv-org.github.io/iptv/languages/eng.m3u") result.body = FakeIptvOrgEnglish();
        else result.status = 404;
    } else if (url == "https://lists.invalid/fallback.m3u") {
        result.body = net::WideToUtf8(L"#EXTM3U\n"
                                      L"#EXTINF:-1 group-title=\"Québec\",Fallback channel\nhttp://repro.invalid/alternative.ts\n"
                                      L"#EXTINF:-1 group-title=\"Québec\",Fallback channel\nhttps://repro.invalid/alternative.ts\n"
                                      L"#EXTINF:-1 group-title=\"Québec\",HLS fallback\nhttps://repro.invalid/master.m3u8\n"
                                      L"#EXTINF:-1 group-title=\"Caf\u00E9\",T\u00E9l\u00E9-Qu\u00E9bec\nhttps://repro.invalid/nfc-one.ts\n"
                                      L"#EXTINF:-1 group-title=\"Cafe\u0301\",Te\u0301le\u0301-Que\u0301bec\nhttps://repro.invalid/nfc-two.ts\n");
    } else if (is("https://tv.invalid/") || is("http://TV.INVALID/")) {
        return FakeStream(request, result);
    } else if (url == "https://www.youtube.com/c/two/live" && request.mediaRead == net::HttpRequest::MediaRead::Probe) {
        result.finalUrl = request.url;
        result.body = "<";
    } else if (request.mediaRead == net::HttpRequest::MediaRead::Icy) {
        ++fakeWeb.radioRequests;
        static constexpr const char* titles[] = {"", "StreamTitle='Daft Punk - Get Lucky';StreamUrl='';", "StreamTitle='Adele Hello';",
                                                 "StreamTitle='Get Lucky - Daft Punk';"};
        const int song = fakeWeb.radioSong;
        if (song < 0) return kCannotConnect;
        if (song == 0) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        result.body = titles[song];
    } else if (is("https://lrclib.net/api/")) {
        ++fakeWeb.lyricRequests;
        const auto record = [](const char* artist, const char* title, const char* line) {
            return std::string(R"json({"trackName":")json") + title + R"json(","artistName":")json" + artist +
                   R"json(","duration":200,"syncedLyrics":"[00:01.00])json" + line + R"json("})json";
        };
        if (url == "https://lrclib.net/api/get?artist_name=Daft%20Punk&track_name=Get%20Lucky")
            result.body = record("Daft Punk", "Get Lucky", "Like the legend of the phoenix");
        else if (url == "https://lrclib.net/api/search?q=Adele%20Hello")
            result.body = "[" + record("Adele", "Hello", "Hello, it's me") + "]";
        else if (url == "https://lrclib.net/api/search?q=Get%20Lucky%20Daft%20Punk")
            result.body = "[" + record("Daft Punk", "Get Lucky", "We're up all night to get lucky") + "]";
        else if (is("https://lrclib.net/api/search?")) result.body = "[]";
        else result.status = 404;
    } else return kCannotConnect;
    return S_OK;
}

// While alive, the requests of the application are answered by FakeWebTransport.
struct FakeWebScope {
    FakeWebScope() { net::SetTransport(FakeWebTransport); }
    ~FakeWebScope() {
        PumpUntil([] { return fakeWeb.inFlight == 0; }, 3000); // a search the page gave up may still be running
        net::SetTransport(nullptr);
    }
};

// The Player page fills its list as soon as SoundCloud or Twitch is chosen, searches as the text is typed once it has
// rested, drops the answer of a search that is no longer the last one, and says why when it has nothing to list.
bool PlayerSearch(HWND dlg, HWND player) {
    const HWND source = GetDlgItem(player, IDC_PLAYER_SOURCE), genre = GetDlgItem(player, IDC_PLAYER_GENRE);
    const HWND search = GetDlgItem(player, IDC_PLAYER_SEARCH), list = GetDlgItem(player, IDC_PLAYER_STATIONS);
    const auto notify = [&](HWND control, int id, int code) {
        SendMessageW(player, WM_COMMAND, MAKEWPARAM(id, code), reinterpret_cast<LPARAM>(control));
    };
    const auto pick = [&](int index) {
        SendMessageW(source, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        notify(source, IDC_PLAYER_SOURCE, CBN_SELCHANGE);
    };
    const auto rows = [&] { return static_cast<int>(SendMessageW(list, LB_GETCOUNT, 0, 0)); };
    const auto row = [&](int index) {
        std::wstring text(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXTLEN, static_cast<WPARAM>(index), 0))) + 1, L'\0');
        text.resize(static_cast<size_t>(std::max<LRESULT>(
            0, SendMessageW(list, LB_GETTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data())))));
        return text;
    };
    const auto status = [dlg] { return ItemText(dlg, IDC_STATUS); };
    const auto listed = [&](int count, std::wstring_view first) { return rows() == count && row(0).starts_with(first); };
    const auto says = [&](const std::wstring& message) { return rows() == 1 && row(0) == message && status() == message; };
    const auto wait = [](auto done) { return PumpUntil(done, 5000); };
    const auto rest = [](DWORD ms) { PumpUntil([] { return false; }, ms); }; // longer than the typing delay: 450 ms
    const auto type = [&](const wchar_t* text) { SetWindowTextW(search, text); };
    const auto expect = [&](bool ok, const char* step) {
        if (ok) return true;
        std::fprintf(stderr, "Player search: %d rows, first \"%ls\", status \"%ls\".\n", rows(), row(0).c_str(), status().c_str());
        return Fail(step);
    };

    pick(3); // SoundCloud
    if (!expect(wait([&] { return listed(2, L"Trending one") && status() == TrFormat(L"%d results.", 2); }),
                "SoundCloud source: the trending tracks fill the list without a search"))
        return false;
    type(L"a");
    rest(560);
    if (!expect(fakeWeb.searches == 0 && listed(2, L"Trending one"), "one typed character is not searched")) return false;
    for (const wchar_t* text : {L"am", L"amb", L"ambi"}) {
        type(text);
        rest(60);
    }
    if (!expect(wait([&] { return listed(2, L"Found ambi"); }), "typing searches by itself, without Enter")) return false;
    rest(560);
    if (!expect(fakeWeb.searches == 1 && listed(2, L"Found ambi"), "one search for a whole typing")) return false;
    type(L"chill");
    SendDlgItemMessageW(player, IDC_PLAYER_FIND, BM_CLICK, 0, 0);
    if (!expect(wait([&] { return listed(2, L"Found chill"); }), "Search button: no wait for the typing delay")) return false;
    rest(560);
    if (!expect(fakeWeb.searches == 2, "Search button cancels the typing delay")) return false;
    SetFocus(search);
    type(L"enter");
    SendMessageW(dlg, WM_COMMAND, IDOK, 0);
    if (!expect(wait([&] { return listed(2, L"Found enter"); }), "Enter in the search field")) return false;
    rest(560);
    if (!expect(fakeWeb.searches == 3, "Enter cancels the typing delay")) return false;
    type(L"");
    if (!expect(wait([&] { return listed(2, L"Trending one"); }), "empty field: back to the trending tracks")) return false;
    SendMessageW(list, LB_SETCURSEL, 0, 0);
    notify(list, IDC_PLAYER_STATIONS, LBN_SELCHANGE);
    if (!expect(ItemText(player, IDC_PLAYER_URL) == L"https://soundcloud.com/artist-a/trending-one", "choosing a result fills the link"))
        return false;

    fakeWeb.empty = true;
    type(L"nothing");
    if (!expect(wait([&] { return says(Tr(L"No result.")); }), "search without result: the list says so")) return false;
    SendMessageW(list, LB_SETCURSEL, 0, 0);
    notify(list, IDC_PLAYER_STATIONS, LBN_SELCHANGE);
    if (!expect(SendMessageW(list, LB_GETCURSEL, 0, 0) == LB_ERR && ItemText(player, IDC_PLAYER_URL).starts_with(L"https://"),
                "a message of the list cannot be chosen"))
        return false;
    fakeWeb.empty = false;
    fakeWeb.down = true;
    type(L"offline");
    if (!expect(wait([&] { return says(TrFormat(L"Cannot reach %ls: check your Internet connection.", L"SoundCloud")); }),
                "site unreachable: the list says so"))
        return false;
    fakeWeb.down = false;
    type(L"recovered");
    if (!expect(wait([&] { return listed(2, L"Found recovered"); }), "search again once the site answers")) return false;
    const int pages = fakeWeb.pages;
    fakeWeb.unauthorized = 1;
    type(L"renewme");
    if (!expect(wait([&] { return listed(2, L"Found renewme"); }) && fakeWeb.pages == pages + 1,
                "client id rejected once: renewed, the search succeeds"))
        return false;
    fakeWeb.unauthorized = 2;
    type(L"stillbad");
    if (!expect(wait([&] { return says(TrFormat(L"%ls search failed: %ls", L"SoundCloud", L"HTTP 401")); }) && fakeWeb.pages == pages + 2,
                "client id rejected twice: the list gives the reason"))
        return false;

    type(L"slowone"); // answered after 700 ms: by then the next typing has been searched
    rest(520);
    type(L"fast");
    if (!expect(wait([&] { return listed(2, L"Found fast"); }), "the last typing is searched")) return false;
    PumpUntil([] { return fakeWeb.inFlight == 0; }, 5000);
    rest(150);
    if (!expect(listed(2, L"Found fast"), "the answer of an earlier search is dropped")) return false;

    pick(4); // Twitch
    if (!expect(wait([&] { return listed(2, L"RunnerOne"); }), "Twitch source: the live channels fill the list without a search"))
        return false;
    type(L"ambient");
    if (!expect(wait([&] { return listed(1, L"Found ambient"); }), "Twitch: typing searches the channels")) return false;
    type(L"");
    if (!expect(wait([&] { return listed(2, L"RunnerOne"); }), "Twitch: empty field, the live channels again")) return false;
    SendMessageW(genre, CB_SETCURSEL, 1, 0); // clips need a channel name
    notify(genre, IDC_PLAYER_GENRE, CBN_SELCHANGE);
    if (!expect(rows() == 1 && row(0) == Tr(L"Enter something to search."), "Twitch clips: nothing to list without a channel"))
        return false;
    SendMessageW(genre, CB_SETCURSEL, 0, 0);
    notify(genre, IDC_PLAYER_GENRE, CBN_SELCHANGE);
    if (!expect(wait([&] { return listed(2, L"RunnerOne"); }), "Twitch channels again: the live channels")) return false;

    PumpUntil([] { return fakeWeb.inFlight == 0; }, 5000);
    const int requests = fakeWeb.calls;
    pick(2); // YouTube: nothing to list before a query
    rest(560);
    if (!expect(rows() == 1 && row(0) == Tr(L"Enter something to search.") && fakeWeb.calls == requests,
                "YouTube source: no request without a query"))
        return false;
    type(L"yt");
    if (!expect(wait([&] { return listed(1, L"Found yt"); }), "YouTube: typing searches without a key")) return false;
    pick(0);
    type(L"");
    std::printf("Player search: SoundCloud and Twitch lists, typing delay, stale answers, messages and id renewal verified (%d requests, none to the network).\n",
                fakeWeb.calls.load());
    return true;
}

// Podcasts, Audius and the Internet Archive answer through their open APIs (here the fake web): "dua lipa" typed with a
// no-break space and a zero-width space is searched as "dua lipa", titles in every script fill the rows, a chosen row fills
// the link, Audius lists its trending tracks at once, and an Archive item is read as a playlist of its files.
bool PlayerCatalogs(HWND dlg, HWND player) {
    const HWND source = GetDlgItem(player, IDC_PLAYER_SOURCE), search = GetDlgItem(player, IDC_PLAYER_SEARCH);
    const HWND list = GetDlgItem(player, IDC_PLAYER_STATIONS);
    const auto notify = [&](HWND control, int id, int code) {
        SendMessageW(player, WM_COMMAND, MAKEWPARAM(id, code), reinterpret_cast<LPARAM>(control));
    };
    const auto pick = [&](int index) {
        SendMessageW(source, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        notify(source, IDC_PLAYER_SOURCE, CBN_SELCHANGE);
    };
    const auto select = [&](int index) {
        SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(index), 0);
        notify(list, IDC_PLAYER_STATIONS, LBN_SELCHANGE);
    };
    const auto open = [&](int index) {
        select(index);
        notify(list, IDC_PLAYER_STATIONS, LBN_DBLCLK);
    };
    const auto rows = [&] { return static_cast<int>(SendMessageW(list, LB_GETCOUNT, 0, 0)); };
    const auto row = [&](int index) {
        std::wstring text(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXTLEN, static_cast<WPARAM>(index), 0))) + 1, L'\0');
        text.resize(static_cast<size_t>(std::max<LRESULT>(
            0, SendMessageW(list, LB_GETTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data())))));
        return text;
    };
    const auto name = [&](int index) {
        wchar_t text[64]{};
        SendMessageW(source, CB_GETLBTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text));
        return std::wstring(text);
    };
    const auto status = [dlg] { return ItemText(dlg, IDC_STATUS); };
    const auto note = [player] { return ItemText(player, IDC_PLAYER_NOTE); };
    const auto wait = [](auto done) { return PumpUntil(done, 5000); };
    const auto rest = [](DWORD ms) { PumpUntil([] { return false; }, ms); };
    const auto type = [&](const wchar_t* text) { SetWindowTextW(search, text); };
    const auto idle = [&] { return rows() == 1 && row(0) == Tr(L"Enter something to search."); };
    const auto expect = [&](bool ok, const char* step) {
        if (ok) return true;
        std::fprintf(stderr, "Player catalogs: %d rows, first \"%ls\", status \"%ls\".\n", rows(), row(0).c_str(), status().c_str());
        return Fail(step);
    };
    const std::wstring dot = L"  \u00B7  ";
    const std::wstring duaLipa = L" dua\u00A0lipa\u200B ";

    if (!expect(name(5) == Tr(L"Podcasts") && name(6) == L"Audius" && name(7) == L"Internet Archive", "three open catalogs among the sources"))
        return false;
    PumpUntil([] { return fakeWeb.inFlight == 0; }, 5000);
    int asked = fakeWeb.catalogRequests;
    pick(5);
    rest(560);
    if (!expect(idle() && fakeWeb.catalogRequests == asked && note() == Tr(L"Apple Podcasts directory; each episode plays from its publisher's server.") &&
                    ItemText(player, IDC_PLAYER_SAVE) == Tr(L"Website") && !IsWindowVisible(GetDlgItem(player, IDC_PLAYER_GENRE)),
                "Podcasts source: its note and Website button, nothing asked without a query"))
        return false;
    type(duaLipa.c_str());
    const std::wstring episode = L"Dua Lipa: \u201CRadical Optimism\u201D \u2728" + dot + L"At Your Service" + dot + L"45:22" + dot + L"2024-05-03";
    if (!expect(wait([&] { return rows() == 2 && row(0) == episode; }) && status() == TrFormat(L"%d results.", 2) &&
                    row(1) == L"\u30C7\u30E5\u30A2\u30FB\u30EA\u30D1\u7279\u96C6 \U0001F3A7" + dot + L"J-POP \u30E9\u30B8\u30AA" + dot + L"2023-11-20",
                "Podcasts: \"dua lipa\" typed with odd spaces is searched cleaned; English and Japanese episodes listed"))
        return false;
    select(0);
    if (!expect(ItemText(player, IDC_PLAYER_URL) == L"https://podcast.invalid/dua.mp3", "Podcasts: choosing an episode fills its link")) return false;
    type(L"zzz");
    if (!expect(wait([&] { return rows() == 1 && row(0) == Tr(L"No result."); }), "Podcasts: nothing found, the list says so")) return false;

    asked = fakeWeb.catalogRequests;
    pick(6);
    const std::wstring trending = L"Trending \u2605" + dot + L"\uFF21\uFF52\uFF54\uFF49\uFF53\uFF54" + dot + L"1:01";
    if (!expect(wait([&] { return rows() == 1 && row(0) == trending; }) && fakeWeb.catalogRequests == asked + 1 &&
                    note() == Tr(L"Audius: music shared by its artists, through the open Audius API."),
                "Audius source: the trending tracks fill the list at once"))
        return false;
    type(L"dua lipa");
    const std::wstring track = L"Dua Lipa \u2013 Levitating (Remix) \U0001F680" + dot + L"DJ Nov\u00E1" + dot + L"3:23" + dot + L"Electronic";
    if (!expect(wait([&] { return rows() == 1 && row(0) == track; }), "Audius: \"dua lipa\" lists the playable track, not the gated one")) return false;
    select(0);
    if (!expect(ItemText(player, IDC_PLAYER_URL) == L"https://api.audius.co/v1/tracks/D7KyD/stream?app_name=MaximusAudio",
                "Audius: choosing a track fills its stream address, which names the app"))
        return false;
    type(L"");
    if (!expect(wait([&] { return rows() == 1 && row(0) == trending; }), "Audius: empty field, the trending tracks again")) return false;

    asked = fakeWeb.catalogRequests;
    pick(7);
    rest(560);
    if (!expect(idle() && fakeWeb.catalogRequests == asked &&
                    note() == Tr(L"Internet Archive: a public library of recordings and videos; each item has its own rights."),
                "Internet Archive source: nothing asked without a query"))
        return false;
    type(duaLipa.c_str());
    const std::wstring audioItem = L"Dua Lipa - Don\u2019t Start Now" + dot + L"Dua Lipa" + dot + L"2020";
    const std::wstring videoItem = L"Glastonbury 2024 \u2013 Dua Lipa \U0001F3A4" + dot + L"BBC" + dot + Tr(L"Video") + dot + L"2024";
    if (!expect(wait([&] { return rows() == 2 && row(0) == audioItem; }) && row(1) == videoItem, "Internet Archive: \"dua lipa\" lists audio and video items"))
        return false;
    select(0);
    if (!expect(ItemText(player, IDC_PLAYER_URL) == L"https://archive.org/details/empty-item", "Internet Archive: choosing an item fills its page")) return false;
    asked = fakeWeb.catalogRequests;
    const auto playerStatus = [player] { return ItemText(player, IDC_PLAYER_STATUS); };
    open(0);
    if (!expect(wait([&] { return playerStatus() == Tr(L"This playlist contains no playable link."); }) && fakeWeb.catalogRequests == asked + 1,
                "Internet Archive: an item is read as a playlist; without a playable file it says so"))
        return false;
    open(1);
    if (!expect(wait([&] { return playerStatus() == TrFormat(L"Playlist unavailable (0x%08lX).", static_cast<unsigned long>(kCannotConnect)); }),
                "Internet Archive: an item that cannot be read says why"))
        return false;
    pick(0);
    type(L"");
    std::printf("Player catalogs: Podcasts, Audius and Internet Archive searched for \"dua lipa\" (%d requests to the fake APIs).\n",
                fakeWeb.catalogRequests.load());
    return true;
}

// The Network source lists the media servers of the local network and the shared folders of Windows, opens their folders,
// searches below them, and keeps the shares the user adds. The discovery and the media server are fakes: nothing leaves
// the machine.
bool PlayerNetwork(HWND dlg, HWND player) {
    const NetworkTree tree;
    const FakeDiscoveryScope discovery;
    fakeMedia.driveRoot = tree.root.wstring();
    const HWND source = GetDlgItem(player, IDC_PLAYER_SOURCE), genre = GetDlgItem(player, IDC_PLAYER_GENRE);
    const HWND field = GetDlgItem(player, IDC_PLAYER_SEARCH), list = GetDlgItem(player, IDC_PLAYER_STATIONS);
    const HWND link = GetDlgItem(player, IDC_PLAYER_URL);
    const auto notify = [&](HWND control, int id, int code) {
        SendMessageW(player, WM_COMMAND, MAKEWPARAM(id, code), reinterpret_cast<LPARAM>(control));
    };
    const auto pick = [&](int index) {
        SendMessageW(source, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        notify(source, IDC_PLAYER_SOURCE, CBN_SELCHANGE);
    };
    const auto choose = [&](int index) {
        SendMessageW(genre, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        notify(genre, IDC_PLAYER_GENRE, CBN_SELCHANGE);
    };
    const auto select = [&](int index) {
        SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(index), 0);
        notify(list, IDC_PLAYER_STATIONS, LBN_SELCHANGE);
    };
    const auto open = [&](int index) { // a double click: a folder opens, the first row goes back
        select(index);
        notify(list, IDC_PLAYER_STATIONS, LBN_DBLCLK);
    };
    const auto click = [&](int id) { SendDlgItemMessageW(player, id, BM_CLICK, 0, 0); };
    const auto type = [&](const wchar_t* text) { SetWindowTextW(field, text); };
    const auto enabled = [&](int id) { return IsWindowEnabled(GetDlgItem(player, id)) != FALSE; };
    const auto status = [dlg] { return ItemText(dlg, IDC_STATUS); };
    const auto rows = [&] { return static_cast<int>(SendMessageW(list, LB_GETCOUNT, 0, 0)); };
    const auto row = [&](int index) {
        std::wstring text(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXTLEN, static_cast<WPARAM>(index), 0))) + 1, L'\0');
        text.resize(static_cast<size_t>(std::max<LRESULT>(
            0, SendMessageW(list, LB_GETTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data())))));
        return text;
    };
    const auto server = [&](int index) {
        std::wstring text(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(genre, CB_GETLBTEXTLEN, static_cast<WPARAM>(index), 0))) + 1, L'\0');
        text.resize(static_cast<size_t>(std::max<LRESULT>(
            0, SendMessageW(genre, CB_GETLBTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data())))));
        return text;
    };
    const auto showing = [&](const std::vector<std::wstring>& expected) {
        if (rows() != static_cast<int>(expected.size())) return false;
        for (size_t i = 0; i < expected.size(); ++i)
            if (row(static_cast<int>(i)) != expected[i]) return false;
        return true;
    };
    const auto servers = [&](const std::vector<std::wstring>& expected) {
        if (SendMessageW(genre, CB_GETCOUNT, 0, 0) != static_cast<LRESULT>(expected.size())) return false;
        for (size_t i = 0; i < expected.size(); ++i)
            if (server(static_cast<int>(i)) != expected[i]) return false;
        return true;
    };
    const auto chosen = [&] { return static_cast<int>(SendMessageW(genre, CB_GETCURSEL, 0, 0)); };
    const auto selected = [&] { return static_cast<int>(SendMessageW(list, LB_GETCURSEL, 0, 0)); };
    const auto wait = [](auto done) { return PumpUntil(done, 5000); };
    const auto scanned = [&](int before) { return wait([before] { return fakeMedia.discoveries >= before + 2 && fakeMedia.inFlight == 0; }); };
    const auto storedShares = [] {
        wchar_t value[1024]{};
        DWORD size = sizeof(value);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\MaximusAudio\\Player", L"NetworkShares", RRF_RT_REG_MULTI_SZ, nullptr, value, &size) != ERROR_SUCCESS)
            return std::wstring(L"<none>");
        std::wstring joined;
        for (const wchar_t* share = value; *share; share += wcslen(share) + 1) joined += (joined.empty() ? L"" : L"|") + std::wstring(share);
        return joined;
    };
    const auto lastSearch = [] {
        const std::scoped_lock hold(fakeMedia.guard);
        return std::pair{fakeMedia.container, fakeMedia.criteria};
    };
    const auto criteriaFor = [](const std::string& word, bool mediaOnly) {
        std::string text = "(dc:title contains \"" + word + "\" or upnp:artist contains \"" + word + "\" or upnp:album contains \"" + word + "\")";
        if (mediaOnly) text += " and (upnp:class derivedfrom \"object.item.audioItem\" or upnp:class derivedfrom \"object.item.videoItem\")";
        return text;
    };
    const auto expect = [&](bool ok, const char* step) {
        if (ok) return true;
        std::fprintf(stderr, "Player network: %d rows, status \"%s\".\n", rows(), net::WideToUtf8(status()).c_str());
        for (int i = 0; i < std::min(rows(), 8); ++i) std::fprintf(stderr, "  row %d: \"%s\"\n", i, net::WideToUtf8(row(i)).c_str());
        return Fail(step);
    };
    const std::wstring dot = L"  \u00B7  ", up = L"\u25C4 ..", folder = L"\u25BA ";
    const std::wstring songA = L"Song A" + dot + L"Artist A" + dot + L"Blue", blueSong = L"Blue Song" + dot + L"Artist A" + dot + L"Blue",
                       rock = L"Rock & Roll" + dot + L"Artist B";
    const std::wstring nasLabel = std::wstring(L"Living room NAS \u2014 ") + Tr(L"Media server (DLNA)");
    const std::wstring driveLabel = std::wstring(L"Z: (\\\\nas\\music) \u2014 ") + Tr(L"Mapped drive");
    const std::wstring shareName = L"\\\\x.invalid\\music\\jazz", shareLabel = shareName + L" \u2014 " + Tr(L"Shared folder");
    const auto items = [](int count) { return TrFormat(L"%d items.", count); };
    const auto results = [](int count) { return TrFormat(L"%d results.", count); };
    const auto nasRows = [&] { return showing({folder + L"Albums", folder + L"Empty", folder + L"Broken", L"Root track" + dot + L"Root Artist"}); };
    const auto albumRows = [&] { return showing({up, folder + L"Blue", songA, rock, L"Clip"}); };
    const auto treeRows = [&] { return showing({folder + L"Albums", folder + L"Empty", L"Intro"}); };
    const auto nas = [&] { return nasRows() && status() == items(4); };
    const auto albums = [&] { return albumRows() && status() == items(4); };
    const auto driveRoot = [&] { return treeRows() && status() == items(3); };
    const std::wstring looking = Tr(L"Looking for media servers…"), nothing = Tr(L"No server found. Add a shared folder.");

    // No server yet: the page says that it looks, then how to add a folder, and refuses what is not a share.
    pick(kSourceNetwork);
    if (!expect(rows() == 1 && row(0) == looking && status() == looking, "Network source: the list says that it looks for servers")) return false;
    if (!expect(wait([&] { return rows() == 1 && row(0) == nothing && status() == nothing; }),
                "Network source: with no server, the list says how to add a folder"))
        return false;
    wchar_t sourceName[64]{};
    SendMessageW(source, CB_GETLBTEXT, kSourceNetwork, reinterpret_cast<LPARAM>(sourceName));
    if (!expect(servers({}) && ItemText(player, IDC_PLAYER_GENRE_LABEL) == Tr(L"&Server") && ItemText(player, IDC_PLAYER_SAVE) == Tr(L"Add share") &&
                    ItemText(player, IDC_PLAYER_REMOVE) == Tr(L"Remove share") && enabled(IDC_PLAYER_SAVE) && !enabled(IDC_PLAYER_REMOVE) &&
                    SendMessageW(source, CB_GETCOUNT, 0, 0) == kSourceCount && std::wstring_view(sourceName) == Tr(L"Network"),
                "Network source: the server list, its labels and its buttons"))
        return false;
    SetWindowTextW(link, L"C:\\Music");
    click(IDC_PLAYER_SAVE);
    if (!expect(status() == TrFormat(L"Type a shared folder in the Link box, for example %ls.", L"\\\\server\\music") && GetFocus() == link &&
                    servers({}) && storedShares() == L"<none>",
                "Network source: a local folder is not a share"))
        return false;

    // A media server appears: Search without text looks again, and the first server opens.
    fakeMedia.serverUp = true;
    int scans = fakeMedia.discoveries, reads = fakeMedia.browses;
    type(L"");
    click(IDC_PLAYER_FIND);
    if (!expect(wait(nas) && scanned(scans), "Network source: Search without text looks for the servers again and opens the first one"))
        return false;
    if (!expect(servers({nasLabel}) && chosen() == 0 && ItemText(player, IDC_PLAYER_NOTE) == L"Living room NAS" && enabled(IDC_PLAYER_SAVE) &&
                    !enabled(IDC_PLAYER_REMOVE) && fakeMedia.browses == reads + 1,
                "Network source: the server is listed and chosen; only a share can be removed"))
        return false;

    // Folders open one by one, folders first, with the way back; a track fills the link and joins the queue.
    open(0);
    if (!expect(wait(albums) && ItemText(player, IDC_PLAYER_NOTE) == L"Living room NAS \u203A Albums",
                "Network source: a folder lists its tracks, folders first, below the way back"))
        return false;
    select(2);
    if (!expect(ItemText(player, IDC_PLAYER_URL) == L"http://media.invalid:8200/media/a1.mp3" && enabled(IDC_PLAYER_ENQUEUE),
                "Network source: a track fills the link"))
        return false;
    select(1);
    if (!expect(ItemText(player, IDC_PLAYER_URL).empty() && !enabled(IDC_PLAYER_ENQUEUE), "Network source: a folder has no link and cannot be queued"))
        return false;
    select(3);
    if (!expect(ItemText(player, IDC_PLAYER_URL) == L"http://media.invalid:8200/media/rock%20roll.mp3" && enabled(IDC_PLAYER_ENQUEUE),
                "Network source: a space of the address is escaped"))
        return false;
    click(IDC_PLAYER_ENQUEUE);
    if (!expect(status() == TrFormat(L"“%ls” added to the queue.", L"Rock & Roll"), "Network source: a track joins the queue")) return false;
    open(0);
    if (!expect(wait(nas) && selected() == 0, "Network source: the way back lists the parent folder, the folder left selected")) return false;
    const std::wstring refused = TrFormat(L"The server answered: %ls", L"No such object (701)");
    open(2);
    if (!expect(wait([&] { return rows() == 2 && row(0) == up && row(1) == refused && status() == refused; }),
                "Network source: the error of the server is in the list"))
        return false;
    open(0);
    if (!expect(wait(nas) && selected() == 2, "Network source: the way back from a folder that cannot be read")) return false;
    open(1);
    if (!expect(wait([&] { return showing({up, Tr(L"This folder is empty.")}) && status() == items(0); }),
                "Network source: an empty folder says so"))
        return false;
    open(0);
    if (!expect(wait(nas), "Network source: the way back from an empty folder")) return false;

    // Search below the folder shown: by the server when it can, folder by folder when it cannot.
    open(0);
    if (!expect(wait(albums), "Network source: the folder opens again")) return false;
    int sent = fakeMedia.searches;
    type(L"blue");
    click(IDC_PLAYER_FIND);
    const bool searching = status() == TrFormat(L"Searching %ls…", L"Living room NAS");
    if (!expect(searching && wait([&] { return showing({up, songA, blueSong}) && status() == results(2); }),
                "Network source: a search lists the tracks below the folder, below the way back"))
        return false;
    auto received = lastSearch();
    if (!expect(received.first == "1" && received.second == criteriaFor("blue", true) && fakeMedia.searches == sent + 1,
                "Network source: the server receives the folder and the words, limited to audio and video"))
        return false;
    reads = fakeMedia.browses;
    open(0);
    if (!expect(albumRows() && fakeMedia.browses == reads, "Network source: the way back from the results shows the folder at once")) return false;
    type(L"zzz");
    click(IDC_PLAYER_FIND);
    if (!expect(wait([&] { return showing({up, Tr(L"No result.")}) && status() == Tr(L"No result."); }), "Network source: a search without result says so"))
        return false;
    open(0);
    fakeMedia.searchMode = 1; // the server refuses the Search command
    sent = fakeMedia.searches;
    reads = fakeMedia.browses;
    type(L"rock");
    click(IDC_PLAYER_FIND);
    if (!expect(wait([&] { return showing({up, rock}) && status() == results(1); }) && fakeMedia.searches == sent + 1 && fakeMedia.browses >= reads + 2,
                "Network source: a server that refuses the search is read folder by folder"))
        return false;
    open(0);
    fakeMedia.searchMode = 2; // the server cannot search
    sent = fakeMedia.searches;
    type(L"song");
    click(IDC_PLAYER_FIND);
    if (!expect(wait([&] { return showing({up, songA, blueSong}) && status() == results(2); }) && fakeMedia.searches == sent,
                "Network source: a server without search is read folder by folder, with no search command"))
        return false;
    open(0);
    fakeMedia.searchMode = 3; // the server cannot filter by class: it returns the folders too
    type(L"blue");
    click(IDC_PLAYER_FIND);
    if (!expect(wait([&] { return showing({up, songA, blueSong}) && status() == results(2); }), "Network source: the folders of a search are left out"))
        return false;
    received = lastSearch();
    if (!expect(received.second == criteriaFor("blue", false), "Network source: no class filter when the server cannot apply it")) return false;
    fakeMedia.searchMode = 0;
    open(0);

    // A mapped drive appears next to the server and lists a folder of the machine.
    fakeMedia.driveUp = true;
    scans = fakeMedia.discoveries;
    type(L"");
    click(IDC_PLAYER_FIND);
    if (!expect(wait(albums) && scanned(scans) && servers({nasLabel, driveLabel}) && chosen() == 0,
                "Network source: Search without text lists the folder again and finds the drive"))
        return false;
    choose(1);
    if (!expect(wait(driveRoot) && ItemText(player, IDC_PLAYER_NOTE) == L"Z: (\\\\nas\\music)" && !enabled(IDC_PLAYER_REMOVE),
                "Network source: a drive lists its folders and media files, not the hidden or other files"))
        return false;
    select(2);
    if (!expect(ItemText(player, IDC_PLAYER_URL) == (tree.root / L"Intro.mp3").wstring(), "Network source: a file of the drive fills the link with its path"))
        return false;
    open(0);
    if (!expect(wait([&] { return showing({up, folder + L"Blue", L"first"}) && status() == items(2); }), "Network source: a folder of the drive"))
        return false;
    type(L"blue");
    click(IDC_PLAYER_FIND);
    if (!expect(wait([&] { return showing({up, L"blue song" + dot + L"Blue"}) && status() == results(1); }),
                "Network source: a search of a drive names the folder of each file"))
        return false;
    open(0);
    if (!expect(showing({up, folder + L"Blue", L"first"}), "Network source: the way back from the results of a drive")) return false;
    open(0);
    if (!expect(wait(driveRoot) && selected() == 0, "Network source: the way back to the root of the drive")) return false;
    type(L"albums");
    click(IDC_PLAYER_FIND);
    if (!expect(wait([&] { return showing({up, L"blue song" + dot + L"Blue", L"first" + dot + L"Albums"}) && status() == results(2); }),
                "Network source: a search of a drive reads every subfolder, in natural order"))
        return false;
    open(0);
    open(1);
    if (!expect(wait([&] { return showing({up, Tr(L"This folder is empty.")}) && status() == items(0); }), "Network source: an empty folder of the drive"))
        return false;
    choose(0);
    if (!expect(wait(nas), "Network source: back to the media server")) return false;

    // Shares: typed in the link box, kept in the registry, listed once whatever the way they are written, removed again.
    SetWindowTextW(link, L"//x.invalid/music/jazz");
    click(IDC_PLAYER_SAVE);
    if (!expect(servers({nasLabel, driveLabel, shareLabel}) && chosen() == 2 && enabled(IDC_PLAYER_REMOVE) &&
                    status() == TrFormat(L"Share “%ls” added.", shareName.c_str()) && storedShares() == shareName,
                "Network source: a share joins the servers, is chosen and is kept"))
        return false;
    SetWindowTextW(link, L"smb://X.invalid/Music/Jazz/");
    click(IDC_PLAYER_SAVE);
    if (!expect(servers({nasLabel, driveLabel, shareLabel}) && chosen() == 2 && storedShares() == shareName &&
                    status() == TrFormat(L"Opening %ls…", shareName.c_str()),
                "Network source: the same share written another way is not added twice"))
        return false;
    scans = fakeMedia.discoveries;
    click(IDC_PLAYER_REMOVE);
    if (!expect(status() == TrFormat(L"Share “%ls” removed.", shareName.c_str()) && servers({nasLabel, driveLabel}) && storedShares() == L"<none>",
                "Network source: a share is removed from the list and from the registry"))
        return false;
    if (!expect(wait(nas) && scanned(scans) && chosen() == 0, "Network source: the first server opens again once a share is removed")) return false;

    // Leaving the source and coming back shows the folder again without reading it.
    open(0);
    if (!expect(wait(albums), "Network source: the folder opens before leaving the source")) return false;
    reads = fakeMedia.browses;
    scans = fakeMedia.discoveries;
    pick(0);
    pick(kSourceNetwork);
    if (!expect(albumRows() && ItemText(player, IDC_PLAYER_NOTE) == L"Living room NAS \u203A Albums" && servers({nasLabel, driveLabel}) &&
                    chosen() == 0 && fakeMedia.browses == reads,
                "Network source: coming back shows the folder where it was left, without reading it"))
        return false;
    if (!expect(scanned(scans), "Network source: the servers are looked for again when the source opens")) return false;
    pick(kSourceQueue);
    if (!expect(rows() == 1 && row(0) == L"1. Rock & Roll" + dot + L"Artist B", "Network source: the track chosen on the server is in the queue")) return false;
    click(IDC_PLAYER_ENQUEUE); // Clear
    if (!expect(rows() == 0, "Network source: queue emptied")) return false;
    pick(0);
    type(L"");
    fakeMedia.serverUp = fakeMedia.driveUp = false;
    std::printf("Player network: servers, folders, searches by every kind of server, drive and shares verified (%d commands to the fake server).\n",
                fakeMedia.browses.load() + fakeMedia.searches.load() + fakeMedia.capabilities.load());
    return true;
}

// This computer: the place list, the files that the search brings as it goes (here a prepared tree in place of the folders
// and drives of Windows), the filter typed in the search box (case, accents and scripts), another place, Refresh, the
// queue, the list kept while the source is left and chosen again, and the place list that follows the drives.
bool PlayerLocal(HWND dlg, HWND player) {
    namespace fs = std::filesystem;
    struct Tree {
        fs::path root;
        Tree() {
            root = fs::temp_directory_path() / (L"maximus-local-ui-" + std::to_wstring(GetCurrentProcessId()) + L" \u00E9 \u2615");
            std::error_code ignored;
            fs::remove_all(root, ignored);
        }
        ~Tree() {
            local::SetPlacesForTest({});
            std::error_code ignored;
            fs::remove_all(root, ignored);
        }
        void Add(const fs::path& relative, size_t kib = 120) const {
            const fs::path file = root / relative;
            std::error_code ignored;
            fs::create_directories(file.parent_path(), ignored);
            std::ofstream(file, std::ios::binary) << std::string(kib * 1024, '\0');
        }
    } tree;
    tree.Add(L"Music\\Alpha.mp3");
    tree.Add(L"Music\\Track 10.flac");
    tree.Add(L"Music\\Track 2.flac");
    tree.Add(L"Music\\M\u00F6tley Cr\u00FCe\\Kickstart My Heart.mp3");
    tree.Add(L"Music\\Dua Lipa \u2013 Don\u2019t Start Now \U0001F3B5.mp3");
    tree.Add(L"Music\\\u65E5\u672C\u8A9E\u306E\u66F2.flac");
    tree.Add(L"Music\\tiny.mp3", 10);
    tree.Add(L"Music\\notes.txt");
    tree.Add(L"Videos\\Clip.mp4", 300);
    const fs::path music = tree.root / L"Music", videos = tree.root / L"Videos", extra = tree.root / L"Extra";
    const auto places = [&](bool withExtra) {
        std::vector<local::Place> list = {{local::Place::Kind::Computer, L"Everywhere", {}},
                                          {local::Place::Kind::Folder, L"Music", music},
                                          {local::Place::Kind::Folder, L"Videos", videos}};
        if (withExtra) list.push_back({local::Place::Kind::Folder, L"Extra", extra});
        return list;
    };
    local::SetPlacesForTest(places(false));

    const HWND source = GetDlgItem(player, IDC_PLAYER_SOURCE), genre = GetDlgItem(player, IDC_PLAYER_GENRE);
    const HWND field = GetDlgItem(player, IDC_PLAYER_SEARCH), list = GetDlgItem(player, IDC_PLAYER_STATIONS);
    const auto notify = [&](HWND control, int id, int code) {
        SendMessageW(player, WM_COMMAND, MAKEWPARAM(id, code), reinterpret_cast<LPARAM>(control));
    };
    const auto pick = [&](int index) {
        SendMessageW(source, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        notify(source, IDC_PLAYER_SOURCE, CBN_SELCHANGE);
    };
    const auto choose = [&](int index) {
        SendMessageW(genre, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        notify(genre, IDC_PLAYER_GENRE, CBN_SELCHANGE);
    };
    const auto select = [&](int index) {
        SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(index), 0);
        notify(list, IDC_PLAYER_STATIONS, LBN_SELCHANGE);
    };
    const auto click = [&](int id) { SendDlgItemMessageW(player, id, BM_CLICK, 0, 0); };
    const auto type = [&](const wchar_t* text) { SetWindowTextW(field, text); };
    const auto enabled = [&](int id) { return IsWindowEnabled(GetDlgItem(player, id)) != FALSE; };
    const auto shown = [&](int id) { return IsWindowVisible(GetDlgItem(player, id)) != FALSE; };
    const auto status = [dlg] { return ItemText(dlg, IDC_STATUS); };
    const auto rows = [&] { return static_cast<int>(SendMessageW(list, LB_GETCOUNT, 0, 0)); };
    const auto row = [&](int index) {
        std::wstring text(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXTLEN, static_cast<WPARAM>(index), 0))) + 1, L'\0');
        text.resize(static_cast<size_t>(std::max<LRESULT>(
            0, SendMessageW(list, LB_GETTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data())))));
        return text;
    };
    const auto places_count = [&] { return static_cast<int>(SendMessageW(genre, CB_GETCOUNT, 0, 0)); };
    const auto place = [&](int index) {
        std::wstring text(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(genre, CB_GETLBTEXTLEN, static_cast<WPARAM>(index), 0))) + 1, L'\0');
        text.resize(static_cast<size_t>(std::max<LRESULT>(
            0, SendMessageW(genre, CB_GETLBTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data())))));
        return text;
    };
    const auto chosen = [&] { return static_cast<int>(SendMessageW(genre, CB_GETCURSEL, 0, 0)); };
    const auto wait = [](auto done) { return PumpUntil(done, 5000); };
    const auto expect = [&](bool ok, const char* step) {
        if (ok) return true;
        std::fprintf(stderr, "Player local: %d rows, status \"%s\".\n", rows(), net::WideToUtf8(status()).c_str());
        for (int i = 0; i < std::min(rows(), 10); ++i) std::fprintf(stderr, "  row %d: \"%s\"\n", i, net::WideToUtf8(row(i)).c_str());
        return Fail(step);
    };
    const std::wstring dot = L"  \u00B7  ";
    const auto label = [&](const std::wstring& name, const fs::path& folder) { return name + dot + folder.wstring(); };
    const auto found = [](int count) { return TrFormat(L"%d media files found.", count); };
    const auto listed = [&](int count) { return rows() == count && status() == found(count); };
    // The search starts with the source: the files of the places come, the small ones and the other kinds do not.
    pick(kSourceLocal);
    if (!expect(wait([&] { return listed(7); }), "This computer: the media files of the places are listed, the small file and the text are not"))
        return false;
    const std::wstring thisNote = TrFormat(L"Music and videos on this computer. System folders and files under %d KB are skipped.", 100);
    if (!expect(places_count() == 3 && place(0) == L"Everywhere" && place(1) == L"Music" && place(2) == L"Videos" && chosen() == 0 &&
                    ItemText(player, IDC_PLAYER_GENRE_LABEL) == Tr(L"&Place") && shown(IDC_PLAYER_GENRE) && shown(IDC_PLAYER_FIND) &&
                    !shown(IDC_PLAYER_UPDATE) && ItemText(player, IDC_PLAYER_SAVE) == Tr(L"Refresh") &&
                    ItemText(player, IDC_PLAYER_REMOVE) == Tr(L"Play all") && enabled(IDC_PLAYER_SAVE) && enabled(IDC_PLAYER_REMOVE) &&
                    ItemText(player, IDC_PLAYER_NOTE) == thisNote,
                "This computer: the place list, its label, its buttons and its note"))
        return false;
    std::set<std::wstring> first;
    for (int i = 0; i < 5; ++i) first.insert(row(i));
    const std::set<std::wstring> musicRoot = {label(L"Alpha.mp3", music), label(L"Track 2.flac", music), label(L"Track 10.flac", music),
                                              label(L"Dua Lipa \u2013 Don\u2019t Start Now \U0001F3B5.mp3", music),
                                              label(L"\u65E5\u672C\u8A9E\u306E\u66F2.flac", music)};
    if (!expect(first == musicRoot && row(0) == label(L"Alpha.mp3", music) && row(5) == label(L"Kickstart My Heart.mp3", music / L"M\u00F6tley Cr\u00FCe") &&
                    row(6) == label(L"Clip.mp4", videos),
                "This computer: the files of a place come before those of its subfolders, the places in the order of the list"))
        return false;
    const auto at = [&](const std::wstring& name) {
        for (int i = 0; i < 5; ++i)
            if (row(i) == label(name, music)) return i;
        return -1;
    };
    if (!expect(at(L"Track 2.flac") >= 0 && at(L"Track 2.flac") < at(L"Track 10.flac"), "This computer: Track 2 comes before Track 10")) return false;

    // The text typed filters what is displayed: case, accents, invisible characters and scripts do not matter.
    type(L"track");
    if (!expect(wait([&] { return rows() == 2; }) && row(0).starts_with(L"Track 2.flac") && row(1).starts_with(L"Track 10.flac"), "This computer: the filter keeps the tracks"))
        return false;
    type(L"dua\u00A0lipa\u200B");
    if (!expect(wait([&] { return rows() == 1; }) && row(0).starts_with(L"Dua Lipa \u2013"), "This computer: the filter ignores a no-break space and a zero-width space"))
        return false;
    type(L"MOTLEY CRUE");
    if (!expect(wait([&] { return rows() == 1; }) && row(0).starts_with(L"Kickstart My Heart.mp3"), "This computer: the filter ignores case and accents, and reads the folders"))
        return false;
    type(L"\u65E5\u672C\u8A9E");
    if (!expect(wait([&] { return rows() == 1; }) && row(0).starts_with(L"\u65E5\u672C\u8A9E\u306E\u66F2.flac"), "This computer: the filter reads Japanese"))
        return false;
    type(L"nothing like this");
    if (!expect(wait([&] { return rows() == 0; }) && !enabled(IDC_PLAYER_REMOVE), "This computer: no match, nothing to play")) return false;
    type(L"");
    if (!expect(wait([&] { return rows() == 7; }) && enabled(IDC_PLAYER_REMOVE), "This computer: the whole list again")) return false;

    // A row goes to the queue like a file of any other source.
    select(0);
    click(IDC_PLAYER_ENQUEUE);
    if (!expect(status() == TrFormat(L"\u201C%ls\u201D added to the queue.", L"Alpha"), "This computer: a file is added to the queue")) return false;
    pick(kSourceQueue);
    if (!expect(rows() == 1 && row(0) == L"1. Alpha", "This computer: the file is in the queue")) return false;
    click(IDC_PLAYER_ENQUEUE); // Clear
    if (!expect(rows() == 0, "This computer: queue emptied")) return false;

    // Another place searches that place alone.
    pick(kSourceLocal);
    if (!expect(wait([&] { return listed(7); }), "This computer: back on the source")) return false;
    choose(2);
    if (!expect(wait([&] { return listed(1); }) && row(0) == label(L"Clip.mp4", videos), "This computer: the Videos place holds one file")) return false;
    choose(1);
    if (!expect(wait([&] { return listed(6); }), "This computer: the Music place holds six files")) return false;
    choose(0);
    if (!expect(wait([&] { return listed(7); }), "This computer: the entire computer again")) return false;

    // A file that appears is found by Refresh, not before; the list kept while the source is left is the one that was searched.
    tree.Add(L"Music\\Zulu.mp3");
    PumpUntil([] { return false; }, 200);
    if (!expect(rows() == 7, "This computer: the list does not change by itself")) return false;
    click(IDC_PLAYER_SAVE); // Refresh
    if (!expect(wait([&] { return listed(8); }) && row(7) == label(L"Clip.mp4", videos), "This computer: Refresh finds the new file")) return false;
    std::error_code ignored;
    fs::remove(music / L"Zulu.mp3", ignored);
    pick(0);
    pick(kSourceLocal);
    if (!expect(listed(8), "This computer: the list searched a moment ago is shown at once, as it was")) return false;
    click(IDC_PLAYER_SAVE);
    if (!expect(wait([&] { return listed(7); }), "This computer: Refresh drops the file that is gone")) return false;

    // A drive plugged in is added to the places; the place that goes away is replaced by the entire computer, searched again.
    local::SetPlacesForTest(places(true));
    SendMessageW(player, pages::WM_APP_MEDIA_CHANGED, 0, 0);
    if (!expect(wait([&] { return places_count() == 4; }) && place(3) == L"Extra" && chosen() == 0 && rows() == 7, "This computer: a new place joins the list, the search stays")) return false;
    choose(3);
    if (!expect(wait([&] { return listed(0); }), "This computer: a place without files lists nothing")) return false;
    local::SetPlacesForTest(places(false));
    SendMessageW(player, pages::WM_APP_MEDIA_CHANGED, 0, 0);
    if (!expect(wait([&] { return places_count() == 3 && chosen() == 0 && listed(7); }), "This computer: the place that went away is replaced by the entire computer")) return false;

    pick(0);
    type(L"");
    std::printf("Player local: places, progressive search, filter in every script, Refresh, queue, kept list and drives verified.\n");
    return true;
}

// The tag editor. Each of its windows is modal and blocks the call that opened it: a timer drives them, one step per tick,
// and a step that opens another window only posts the click.

// A valid 2 x 2 PNG built by hand (stored deflate block), so that it does not depend on the Windows decoder that draws it.
std::vector<std::uint8_t> TinyPng() {
    std::vector<std::uint8_t> png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    const auto big = [](std::vector<std::uint8_t>& out, std::uint32_t value) {
        for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<std::uint8_t>(value >> shift));
    };
    const auto chunk = [&](const char* type, const std::vector<std::uint8_t>& data) {
        std::vector<std::uint8_t> body(type, type + 4);
        body.insert(body.end(), data.begin(), data.end());
        std::uint32_t crc = 0xFFFFFFFFu;
        for (const std::uint8_t byte : body) {
            crc ^= byte;
            for (int bit = 0; bit < 8; ++bit) crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
        }
        big(png, static_cast<std::uint32_t>(data.size()));
        png.insert(png.end(), body.begin(), body.end());
        big(png, ~crc);
    };
    std::vector<std::uint8_t> header;
    big(header, 2);
    big(header, 2);
    header.insert(header.end(), {8, 2, 0, 0, 0}); // 8 bits, RGB, not interlaced
    chunk("IHDR", header);
    std::vector<std::uint8_t> rows;
    for (std::uint8_t row = 0; row < 2; ++row) {
        rows.push_back(0); // filter: none
        for (std::uint8_t column = 0; column < 2; ++column) rows.insert(rows.end(), {static_cast<std::uint8_t>(200 - 120 * row), static_cast<std::uint8_t>(40 + 150 * column), 90});
    }
    std::uint32_t a = 1, b = 0;
    for (const std::uint8_t byte : rows) {
        a = (a + byte) % 65521;
        b = (b + a) % 65521;
    }
    const auto length = static_cast<std::uint8_t>(rows.size());
    std::vector<std::uint8_t> zlib{0x78, 0x01, 0x01, length, 0, static_cast<std::uint8_t>(~length), 0xFF};
    zlib.insert(zlib.end(), rows.begin(), rows.end());
    big(zlib, (b << 16) | a);
    chunk("IDAT", zlib);
    chunk("IEND", {});
    return png;
}

// The editor windows that are open at a given moment, as found by OpenTagWindows.
struct TagWindows {
    HWND editor{}, field{}, box{}, menu{};
};

// The windows of the editor that are open now: the editor, its field window, a message box, a pop-up menu.
TagWindows OpenTagWindows() {
    TagWindows found;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM data) -> BOOL {
        auto& found = *reinterpret_cast<TagWindows*>(data);
        wchar_t type[16]{};
        GetClassNameW(window, type, ARRAYSIZE(type));
        if (!IsWindowVisible(window) || window == active) return TRUE;
        if (!wcscmp(type, L"#32768")) found.menu = window;
        else if (wcscmp(type, L"#32770")) return TRUE;
        else if (GetDlgItem(window, IDC_TAG_TITLE)) found.editor = window;
        else if (GetDlgItem(window, IDC_TAGF_NAME)) found.field = window;
        else found.box = window;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&found));
    return found;
}

// The sentence of a message box.
std::wstring BoxSentence(HWND box) {
    std::wstring sentence;
    EnumChildWindows(box, [](HWND child, LPARAM data) -> BOOL {
        wchar_t type[16]{};
        GetClassNameW(child, type, ARRAYSIZE(type));
        const int length = GetWindowTextLengthW(child);
        const int id = GetDlgCtrlID(child);
        if (_wcsicmp(type, L"Static") || length <= 0 || id == IDC_BRAND || id == IDC_PAGE_TITLE) return TRUE;
        auto& sentence = *reinterpret_cast<std::wstring*>(data);
        sentence.resize(static_cast<size_t>(length) + 1);
        sentence.resize(static_cast<size_t>(GetWindowTextW(child, sentence.data(), length + 1)));
        return FALSE;
    }, reinterpret_cast<LPARAM>(&sentence));
    return sentence;
}

// A list of named steps run one per timer tick while a modal editor window is open. A step returns true when it is done and
// false to be called again at the next tick; the first failed Expect, or a step that does not finish within 400 ticks (10 s),
// ends the script and closes the windows. The name of the step that failed is what the test reports.
struct TagScript {
    struct Step {
        const char* name;
        std::function<bool()> run; // true when done, false to be called again at the next tick
    };
    std::vector<Step> steps;
    size_t next = 0;
    int waited = 0;
    HWND answered{}; // the last message box that a step closed: it may still be on screen for a tick
    std::string failure;

    void Add(const char* name, std::function<bool()> run) { steps.push_back({name, std::move(run)}); }
    // A step that only checks: the script stops at the first one that does not hold.
    void Expect(const char* name, std::function<bool()> holds) {
        steps.push_back({name, [this, name, holds = std::move(holds)] {
                             if (!holds()) failure = name;
                             return true;
                         }});
    }
};
TagScript* tagScript = nullptr;

// Cancels every open window of the editor, innermost first, so that a failed script cannot leave the test blocked.
void CloseTagWindows(const TagWindows& open) {
    if (open.menu) EndMenu();
    for (const HWND window : {open.box, open.field, open.editor})
        if (window) EndDialog(window, IDCANCEL);
}

// Timer of the tag script: runs the current step, builds a diagnostic of what is on screen if a step times out, and
// treats any message box that appears after the last step as a failure (nothing may open by itself).
void CALLBACK TagTick(HWND, UINT, UINT_PTR, DWORD) {
    if (!tagScript) return;
    TagScript& run = *tagScript;
    if (!run.failure.empty()) {
        CloseTagWindows(OpenTagWindows());
    } else if (run.next < run.steps.size()) {
        const TagScript::Step& step = run.steps[run.next];
        if (step.run()) {
            ++run.next;
            run.waited = 0;
        } else if (++run.waited > 400) {
            const TagWindows open = OpenTagWindows();
            run.failure = std::string("timeout: ") + step.name + (open.editor ? "; the editor is open" : "") + (open.field ? "; the field window is open" : "") +
                          (open.menu ? "; a menu is open" : "") +
                          (open.box ? "; a box says: " + net::WideToUtf8(BoxSentence(open.box)) + (open.box == run.answered ? " (the one that was answered)" : " (another one)") : std::string());
        }
    } else if (const TagWindows open = OpenTagWindows(); open.box && open.box != run.answered) { // once the script is done, nothing may open
        run.failure = "unexpected message box: " + net::WideToUtf8(BoxSentence(open.box));
        CloseTagWindows(open);
    }
}

// Runs `open`, which blocks in the windows of the editor, while `run` drives them. Empty when every step held.
std::string DriveTagWindows(TagScript& run, const std::function<void()>& open) {
    tagScript = &run;
    const UINT_PTR timer = SetTimer(nullptr, 0, 25, TagTick);
    open();
    KillTimer(nullptr, timer);
    tagScript = nullptr;
    if (run.failure.empty() && run.next < run.steps.size()) run.failure = std::string("the window closed before: ") + run.steps[run.next].name;
    return run.failure;
}

// The editor as the Player opens it, on a WAV file with a Unicode name, read and written by the real tag engine.
bool PlayerTags(HWND dlg, HWND player) {
    namespace fs = std::filesystem;
    struct Work {
        fs::path folder;
        Work() {
            folder = fs::temp_directory_path() / (L"maximus-tags-ui-" + std::to_wstring(GetCurrentProcessId()) + L" \u00E9 \u2615");
            std::error_code ignored;
            fs::remove_all(folder, ignored);
            fs::create_directories(folder, ignored);
        }
        ~Work() {
            local::SetPlacesForTest({});
            std::error_code ignored;
            for (const auto& entry : fs::directory_iterator(folder, ignored)) SetFileAttributesW(entry.path().c_str(), FILE_ATTRIBUTE_NORMAL);
            fs::remove_all(folder, ignored);
        }
    } work;
    const fs::path song = work.folder / L"Dua Lipa \u2013 Houdini \U0001F3B5.wav";
    const std::vector<std::uint8_t> cover = TinyPng();
    const auto makeSong = [&] {
        SetFileAttributesW(song.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!WriteSilentWave(song, 1)) return false;
        tags::Info info;
        info.fields = {{L"TITLE", {L"Houdini"}}, {L"ARTIST", {L"Dua Lipa"}}, {L"ALBUM", {L"Radical Optimism"}},
                       {L"MOOD", {L"Happy"}},    {L"SCENE", {L"Intro"}}};
        tags::Picture front;
        front.type = L"Front Cover";
        front.description = L"Cover";
        front.data = cover;
        info.pictures.push_back(std::move(front));
        const tags::WriteResult written = tags::Write(song, info);
        return written.status == tags::Status::Ok && written.rejected.empty();
    };
    struct Snapshot {
        std::string bytes;
        fs::file_time_type written;
        bool operator==(const Snapshot&) const = default;
    };
    const auto snapshot = [&] {
        std::ifstream in(song, std::ios::binary);
        std::error_code ignored;
        return Snapshot{std::string(std::istreambuf_iterator<char>(in), {}), fs::last_write_time(song, ignored)};
    };
    const auto value = [](const tags::Info& info, const wchar_t* name) {
        for (const tags::Field& field : info.fields) {
            if (field.name != name) continue;
            std::wstring joined;
            for (const std::wstring& each : field.values) joined += (joined.empty() ? L"" : L"|") + each;
            return joined;
        }
        return std::wstring(L"<none>");
    };
    const auto text = [](HWND window, int id) { return ItemText(window, id); };
    const auto usable = [](HWND window, int id) { return IsWindowEnabled(GetDlgItem(window, id)) != FALSE; };
    const auto post = [](HWND window, int id) { PostMessageW(window, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), reinterpret_cast<LPARAM>(GetDlgItem(window, id))); };
    const auto press = [](HWND window, int id) { SendMessageW(window, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), reinterpret_cast<LPARAM>(GetDlgItem(window, id))); };
    // EndDialog, not a posted click: a message box that is not in the foreground ignores the click.
    const auto answer = [](HWND box, int id) {
        if (tagScript) tagScript->answered = box;
        EndDialog(box, id);
    };
    const auto verdict = [&](const char* step, const std::string& problem) {
        if (problem.empty()) return true;
        std::fprintf(stderr, "Tag editor: %s\n", problem.c_str());
        return Fail(step);
    };
    int released = 0;
    bool saved = false;
    const auto edit = [&](TagScript& run) {
        released = 0;
        saved = false;
        return DriveTagWindows(run, [&] { saved = pages::EditTags(dlg, song, [&] { ++released; }); });
    };
    const auto readBack = [&](tags::Info& info) { return tags::Read(song, info) == tags::Status::Ok; };
    if (!makeSong()) return Fail("Tag editor: the test file, with its tags, is written by the engine");

    // The editor shows what the file holds, takes every kind of change, and saves them: the file then holds exactly that.
    {
        TagScript run;
        HWND editor{}, field{};
        const std::wstring title = L"Houdini \u2728 \u65E5\u672C\u8A9E \u2014 \u00C9dition \U0001F3B5";
        const auto list = [&] { return GetDlgItem(editor, IDC_TAG_FIELDS); };
        const auto cell = [&](int row, int column) {
            wchar_t shown[256]{};
            ListView_GetItemText(list(), row, column, shown, ARRAYSIZE(shown));
            return std::wstring(shown);
        };
        const auto select = [&](int row) { ListView_SetItemState(list(), row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED); };
        const auto rowsShown = [&] { return ListView_GetItemCount(list()); };
        const auto chosenRow = [&] { return ListView_GetNextItem(list(), -1, LVNI_SELECTED); };
        const auto fieldOpens = [&] {
            field = OpenTagWindows().field;
            return field != nullptr;
        };
        const auto fieldCloses = [&] {
            const TagWindows now = OpenTagWindows();
            if (now.box) run.failure = "a message box where the field window should close";
            return !now.field;
        };
        run.Add("the editor opens", [&] {
            editor = OpenTagWindows().editor;
            return editor != nullptr;
        });
        run.Expect("the file and its properties are shown", [&] {
            const std::wstring info = text(editor, IDC_TAG_INFO);
            return text(editor, IDC_TAG_FILE) == song.wstring() && info.starts_with(L"WAV") && info.find(L"48 kHz") != std::wstring::npos &&
                   info.find(L"0:01") != std::wstring::npos && text(editor, IDC_TAG_STATUS) == Tr(L"Separate several artists or genres with ;.");
        });
        run.Expect("the boxes show the tags", [&] {
            return text(editor, IDC_TAG_TITLE) == L"Houdini" && text(editor, IDC_TAG_ARTIST) == L"Dua Lipa" && text(editor, IDC_TAG_ALBUM) == L"Radical Optimism" &&
                   text(editor, IDC_TAG_TRACK).empty() && text(editor, IDC_TAG_LYRICS).empty() && usable(editor, IDOK) && usable(editor, IDCANCEL);
        });
        run.Expect("the other fields are listed, the first one chosen", [&] {
            return rowsShown() == 2 && cell(0, 0) == L"MOOD" && cell(0, 1) == L"Happy" && cell(1, 0) == L"SCENE" && cell(1, 1) == L"Intro" &&
                   chosenRow() == 0 && usable(editor, IDC_TAG_FIELD_ADD) && usable(editor, IDC_TAG_FIELD_EDIT) && usable(editor, IDC_TAG_FIELD_REMOVE);
        });
        run.Expect("the cover: picture, preview, kind, size and type", [&] {
            const std::wstring info = text(editor, IDC_TAG_PICTURE_INFO);
            return SendDlgItemMessageW(editor, IDC_TAG_PICTURES, CB_GETCOUNT, 0, 0) == 1 && SendDlgItemMessageW(editor, IDC_TAG_PICTURE_TYPE, CB_GETCURSEL, 0, 0) == 3 &&
                   SendDlgItemMessageW(editor, IDC_TAG_PICTURE, STM_GETIMAGE, IMAGE_BITMAP, 0) != 0 &&
                   info.find(Tr(L"Front cover")) != std::wstring::npos && info.find(L"PNG") != std::wstring::npos &&
                   info.find(TrFormat(L"%ld \u00D7 %ld pixels", 2L, 2L)) != std::wstring::npos && usable(editor, IDC_TAG_PICTURE_ADD) &&
                   usable(editor, IDC_TAG_PICTURE_SAVE) && usable(editor, IDC_TAG_PICTURE_REMOVE) && usable(editor, IDC_TAG_PICTURE_TYPE);
        });
        run.Add("the tags are typed", [&] {
            SetDlgItemTextW(editor, IDC_TAG_TITLE, title.c_str());
            SetDlgItemTextW(editor, IDC_TAG_ARTIST, L"Dua Lipa; \u00C9ric Prydz ;  ; \u5BAE\u672C");
            SetDlgItemTextW(editor, IDC_TAG_ALBUMARTIST, L"Dua Lipa");
            SetDlgItemTextW(editor, IDC_TAG_TRACK, L"7");
            SetDlgItemTextW(editor, IDC_TAG_DISC, L"1");
            SetDlgItemTextW(editor, IDC_TAG_DATE, L"2024-03-08");
            SetDlgItemTextW(editor, IDC_TAG_GENRE, L"Pop;Dance-pop");
            SetDlgItemTextW(editor, IDC_TAG_COMMENT, L"Premi\u00E8re ligne\r\nDeuxi\u00E8me ligne");
            SetDlgItemTextW(editor, IDC_TAG_LYRICS, L"\u266A Premier vers\r\n\r\nDeuxi\u00E8me vers");
            return true;
        });
        // A field is refused with the reason, and the window stays open to be corrected.
        run.Add("Add opens the field window", [&] {
            post(editor, IDC_TAG_FIELD_ADD);
            return true;
        });
        run.Add("the field window opens", fieldOpens);
        run.Expect("the field window starts empty, with the standard names to pick", [&] {
            return text(field, IDC_TAGF_NAME).empty() && text(field, IDC_TAGF_VALUES).empty() && usable(field, IDC_TAGF_NAME) &&
                   SendDlgItemMessageW(field, IDC_TAGF_NAME, CB_GETCOUNT, 0, 0) > 10 &&
                   SendDlgItemMessageW(field, IDC_TAGF_NAME, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(L"MOOD")) != CB_ERR &&
                   SendDlgItemMessageW(field, IDC_TAGF_NAME, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(L"TITLE")) == CB_ERR;
        });
        struct Refusal {
            std::wstring name, values, sentence;
        };
        const std::wstring badName = Tr(L"A field name has 1 to 64 printable ASCII characters, without = or ~.");
        const std::vector<Refusal> refusals = {{L"bad=name", L"x", badName},
                                               {L"caf\u00E9", L"x", badName},
                                               {std::wstring(65, L'N'), L"x", badName},
                                               {L"title", L"x", TrFormat(L"%ls has its own box in the editor.", L"TITLE")},
                                               {L"Mood Ring", L" \r\n \r\n", Tr(L"Enter at least one value.")}};
        for (const Refusal& refusal : refusals) {
            run.Add("a refused field is sent", [&, refusal] {
                SetDlgItemTextW(field, IDC_TAGF_NAME, refusal.name.c_str());
                SetDlgItemTextW(field, IDC_TAGF_VALUES, refusal.values.c_str());
                post(field, IDOK);
                return true;
            });
            run.Add("a refused field is explained", [&, refusal] {
                const HWND box = OpenTagWindows().box;
                if (!box) return false;
                if (GetWindow(box, GW_OWNER) != field || BoxSentence(box) != refusal.sentence) run.failure = "the refusal of a field: " + net::WideToUtf8(BoxSentence(box));
                answer(box, IDOK);
                return true;
            });
            run.Add("the field window stays open to be corrected", [&] {
                const TagWindows now = OpenTagWindows();
                if (now.box) return false;
                if (now.field != field) run.failure = "the field window closed on a refused field";
                return true;
            });
        }
        run.Add("a valid field is sent", [&] {
            SetDlgItemTextW(field, IDC_TAGF_NAME, L"  mood ring ");
            SetDlgItemTextW(field, IDC_TAGF_VALUES, L"one\r\n  two  \r\n\r\none");
            post(field, IDOK);
            return true;
        });
        run.Add("the field window closes", fieldCloses);
        run.Expect("the new field is listed with its two values, and chosen", [&] {
            return rowsShown() == 3 && cell(2, 0) == L"MOOD RING" && cell(2, 1) == L"one; two" && chosenRow() == 2;
        });
        // An existing field keeps its name; an untouched one is left as it was read.
        run.Add("MOOD is chosen and edited", [&] {
            select(0);
            post(editor, IDC_TAG_FIELD_EDIT);
            return true;
        });
        run.Add("the field window opens for MOOD", fieldOpens);
        run.Expect("the name is fixed, the value shown", [&] {
            return !usable(field, IDC_TAGF_NAME) && text(field, IDC_TAGF_NAME) == L"MOOD" && text(field, IDC_TAGF_VALUES) == L"Happy";
        });
        run.Add("OK without a change", [&] {
            post(field, IDOK);
            return true;
        });
        run.Add("the field window closes (untouched)", fieldCloses);
        run.Expect("MOOD is as it was", [&] { return rowsShown() == 3 && cell(0, 1) == L"Happy" && chosenRow() == 0; });
        run.Add("MOOD is edited again", [&] {
            post(editor, IDC_TAG_FIELD_EDIT);
            return true;
        });
        run.Add("the field window opens again", fieldOpens);
        run.Add("MOOD becomes Sad", [&] {
            SetDlgItemTextW(field, IDC_TAGF_VALUES, L"Sad");
            post(field, IDOK);
            return true;
        });
        run.Add("the field window closes (changed)", fieldCloses);
        run.Expect("MOOD shows Sad, chosen", [&] { return rowsShown() == 3 && cell(0, 0) == L"MOOD" && cell(0, 1) == L"Sad" && chosenRow() == 0; });
        run.Add("SCENE is removed", [&] {
            select(1);
            press(editor, IDC_TAG_FIELD_REMOVE);
            return true;
        });
        run.Expect("SCENE is gone, the next field is chosen", [&] {
            return rowsShown() == 2 && cell(0, 0) == L"MOOD" && cell(1, 0) == L"MOOD RING" && chosenRow() == 1 && usable(editor, IDC_TAG_FIELD_REMOVE);
        });
        // The picture keeps its bytes and takes the type chosen.
        run.Add("the picture type becomes Back cover", [&] {
            SendDlgItemMessageW(editor, IDC_TAG_PICTURE_TYPE, CB_SETCURSEL, 4, 0);
            SendMessageW(editor, WM_COMMAND, MAKEWPARAM(IDC_TAG_PICTURE_TYPE, CBN_SELCHANGE), reinterpret_cast<LPARAM>(GetDlgItem(editor, IDC_TAG_PICTURE_TYPE)));
            return true;
        });
        run.Expect("the picture list shows the new type", [&] {
            wchar_t label[128]{};
            SendDlgItemMessageW(editor, IDC_TAG_PICTURES, CB_GETLBTEXT, 0, reinterpret_cast<LPARAM>(label));
            return std::wstring(label).starts_with(Tr(L"Back cover")) && SendDlgItemMessageW(editor, IDC_TAG_PICTURE_TYPE, CB_GETCURSEL, 0, 0) == 4;
        });
        run.Add("Save", [&] {
            press(editor, IDOK);
            if (released != 1 || usable(editor, IDOK) || usable(editor, IDCANCEL) || usable(editor, IDC_TAG_TITLE) || text(editor, IDC_TAG_STATUS) != Tr(L"Saving\u2026"))
                run.failure = "the editor does not lock itself, or does not let go of the file, while it saves";
            return true;
        });
        if (!verdict("Tag editor: edit and save", edit(run))) return false;
        tags::Info info;
        if (!saved || released != 1 || !readBack(info)) return Fail("Tag editor: the editor reports the save, the file is read again");
        const bool every = value(info, L"TITLE") == title && value(info, L"ARTIST") == L"Dua Lipa|\u00C9ric Prydz|\u5BAE\u672C" && value(info, L"ALBUM") == L"Radical Optimism" &&
                           value(info, L"ALBUMARTIST") == L"Dua Lipa" && value(info, L"TRACKNUMBER") == L"7" && value(info, L"DISCNUMBER") == L"1" &&
                           value(info, L"DATE") == L"2024-03-08" && value(info, L"GENRE") == L"Pop|Dance-pop" &&
                           value(info, L"COMMENT") == L"Premi\u00E8re ligne\nDeuxi\u00E8me ligne" && value(info, L"LYRICS") == L"\u266A Premier vers\n\nDeuxi\u00E8me vers" &&
                           value(info, L"MOOD") == L"Sad" && value(info, L"MOOD RING") == L"one|two" && value(info, L"SCENE") == L"<none>";
        if (!every) {
            for (const tags::Field& each : info.fields) std::fprintf(stderr, "  %s = %s\n", net::WideToUtf8(each.name).c_str(), net::WideToUtf8(value(info, each.name.c_str())).c_str());
            return Fail("Tag editor: the file holds what was typed, in Unicode, with the added, edited and removed fields");
        }
        if (info.pictures.size() != 1 || info.pictures[0].type != L"Back Cover" || info.pictures[0].data != cover || info.pictures[0].description != L"Cover")
            return Fail("Tag editor: the picture keeps its bytes and description and takes the new type");
    }

    // Closing: nothing to lose closes at once; a change asks first, and No keeps the editor and the typed text.
    {
        if (!makeSong()) return Fail("Tag editor: the file for the closing checks");
        const Snapshot before = snapshot();
        for (const int closer : {IDCANCEL, IDOK}) { // Escape and Save, with nothing changed (a space around a value is not a change)
            TagScript run;
            HWND editor{};
            run.Add("the editor opens", [&] {
                editor = OpenTagWindows().editor;
                return editor != nullptr;
            });
            run.Add("only a space is typed, then the window is closed", [&] {
                SetDlgItemTextW(editor, IDC_TAG_TITLE, L"  Houdini ");
                press(editor, closer);
                return true;
            });
            if (!verdict("Tag editor: closing without a change", edit(run))) return false;
            if (saved || released || snapshot() != before) return Fail("Tag editor: nothing changed, so nothing was written, and the file was not touched");
        }
        TagScript run;
        HWND editor{};
        run.Add("the editor opens", [&] {
            editor = OpenTagWindows().editor;
            return editor != nullptr;
        });
        run.Add("a title is typed, then Cancel", [&] {
            SetDlgItemTextW(editor, IDC_TAG_TITLE, L"Changed my mind");
            post(editor, IDCANCEL);
            return true;
        });
        run.Add("the question is asked", [&] {
            const HWND box = OpenTagWindows().box;
            if (!box) return false;
            if (GetWindow(box, GW_OWNER) != editor || BoxSentence(box) != Tr(L"Discard your changes?") || !GetDlgItem(box, IDYES) || !GetDlgItem(box, IDNO))
                run.failure = "the question when closing with changes: " + net::WideToUtf8(BoxSentence(box));
            answer(box, IDNO);
            return true;
        });
        run.Add("No keeps the editor and the text", [&] {
            const TagWindows now = OpenTagWindows();
            if (now.box) return false;
            if (now.editor != editor || text(editor, IDC_TAG_TITLE) != L"Changed my mind") run.failure = "No did not keep the editor as it was";
            post(editor, IDCANCEL);
            return true;
        });
        run.Add("the question is asked again", [&] {
            const HWND box = OpenTagWindows().box;
            if (!box) return false;
            answer(box, IDYES);
            return true;
        });
        if (!verdict("Tag editor: closing with changes", edit(run))) return false;
        if (saved || released || snapshot() != before) return Fail("Tag editor: Yes discards the changes and leaves the file as it was");
    }

    // A read-only file: the editor asks before it clears the attribute, and a refusal changes nothing. A picture can be removed.
    {
        if (!makeSong() || !SetFileAttributesW(song.c_str(), FILE_ATTRIBUTE_READONLY)) return Fail("Tag editor: the read-only file");
        const Snapshot before = snapshot();
        TagScript run;
        HWND editor{};
        run.Add("the editor opens", [&] {
            editor = OpenTagWindows().editor;
            return editor != nullptr;
        });
        run.Add("the picture is removed", [&] {
            press(editor, IDC_TAG_PICTURE_REMOVE);
            return true;
        });
        run.Expect("no picture is left: no preview, the buttons follow", [&] {
            return SendDlgItemMessageW(editor, IDC_TAG_PICTURES, CB_GETCOUNT, 0, 0) == 0 && !usable(editor, IDC_TAG_PICTURES) && !usable(editor, IDC_TAG_PICTURE_TYPE) &&
                   !usable(editor, IDC_TAG_PICTURE_SAVE) && !usable(editor, IDC_TAG_PICTURE_REMOVE) && usable(editor, IDC_TAG_PICTURE_ADD) &&
                   SendDlgItemMessageW(editor, IDC_TAG_PICTURE, STM_GETIMAGE, IMAGE_BITMAP, 0) == 0 && text(editor, IDC_TAG_PICTURE_INFO) == Tr(L"This file has no picture.");
        });
        run.Add("Save", [&] {
            post(editor, IDOK);
            return true;
        });
        run.Add("the file is read-only: the question is asked", [&] {
            const HWND box = OpenTagWindows().box;
            if (!box) return false;
            if (GetWindow(box, GW_OWNER) != editor || BoxSentence(box) != Tr(L"This file is read-only. Remove the read-only attribute and save?"))
                run.failure = "the question about a read-only file: " + net::WideToUtf8(BoxSentence(box));
            answer(box, IDNO);
            return true;
        });
        run.Add("No: the editor stays, the file stays read-only and unchanged", [&] {
            const TagWindows now = OpenTagWindows();
            if (now.box) return false;
            if (now.editor != editor || !usable(editor, IDOK) || released || snapshot() != before ||
                !(GetFileAttributesW(song.c_str()) & FILE_ATTRIBUTE_READONLY))
                run.failure = "a refusal changed the read-only file, or closed the editor";
            post(editor, IDOK);
            return true;
        });
        run.Add("the question is asked again", [&] {
            const HWND box = OpenTagWindows().box;
            if (!box) return false;
            answer(box, IDYES);
            return true;
        });
        if (!verdict("Tag editor: read-only file, picture removed", edit(run))) return false;
        tags::Info info;
        if (!saved || released != 1 || (GetFileAttributesW(song.c_str()) & FILE_ATTRIBUTE_READONLY) || !readBack(info) || !info.pictures.empty() ||
            value(info, L"TITLE") != L"Houdini" || value(info, L"MOOD") != L"Happy" || value(info, L"SCENE") != L"Intro")
            return Fail("Tag editor: Yes clears the attribute and saves; the picture is gone, the other tags stay");
    }

    // A file the editor cannot open is explained, not opened.
    {
        const fs::path notes = work.folder / L"notes.txt", missing = work.folder / L"gone.mp3";
        std::ofstream(notes) << "not a media file";
        const struct {
            fs::path path;
            std::wstring sentence;
        } cases[] = {{missing, Tr(L"The file no longer exists.")}, {notes, Tr(L"This format cannot store tags.")}};
        for (const auto& each : cases) {
            TagScript run;
            run.Add("the explanation", [&] {
                const HWND box = OpenTagWindows().box;
                if (!box) return false;
                if (GetWindow(box, GW_OWNER) != dlg || BoxSentence(box) != each.sentence) run.failure = "the explanation: " + net::WideToUtf8(BoxSentence(box));
                answer(box, IDOK);
                return true;
            });
            bool opened = true;
            const std::string problem = DriveTagWindows(run, [&] { opened = pages::EditTags(dlg, each.path, [&] { ++released; }); });
            if (!verdict("Tag editor: a file that cannot be opened is explained", problem) || opened || OpenTagWindows().editor)
                return Fail("Tag editor: no editor opens for a missing or unsupported file");
        }
    }

    // The way the Player opens it: the right-click menu of a row of the queue, the file, the list refreshed, the notice.
    {
        if (!makeSong()) return Fail("Tag editor: the file for the Player");
        local::SetPlacesForTest({{local::Place::Kind::Computer, L"Everywhere", {}}, {local::Place::Kind::Folder, L"Folder", work.folder}});
        const HWND source = GetDlgItem(player, IDC_PLAYER_SOURCE), list = GetDlgItem(player, IDC_PLAYER_STATIONS);
        const auto pick = [&](int index) {
            SendMessageW(source, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
            SendMessageW(player, WM_COMMAND, MAKEWPARAM(IDC_PLAYER_SOURCE, CBN_SELCHANGE), reinterpret_cast<LPARAM>(source));
        };
        const auto rows = [&] { return static_cast<int>(SendMessageW(list, LB_GETCOUNT, 0, 0)); };
        const auto row = [&](int index) {
            std::wstring label(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXTLEN, static_cast<WPARAM>(index), 0))) + 1, L'\0');
            label.resize(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(label.data())))));
            return label;
        };
        const std::wstring stem = song.stem().wstring(), dot = L"  \u00B7  ";
        pick(kSourceLocal);
        SendMessageW(player, pages::WM_APP_MEDIA_CHANGED, 0, 0);
        SendDlgItemMessageW(player, IDC_PLAYER_SAVE, BM_CLICK, 0, 0); // Refresh: the list kept from the earlier test is not the one wanted
        if (!PumpUntil([&] { return rows() == 1 && ItemText(dlg, IDC_STATUS) == TrFormat(L"%d media files found.", 1); }, 5000)) {
            std::fprintf(stderr, "Tag editor: %d rows, status \"%s\", first row \"%s\"\n", rows(), net::WideToUtf8(ItemText(dlg, IDC_STATUS)).c_str(),
                         rows() ? net::WideToUtf8(row(0)).c_str() : "");
            return Fail("Tag editor: the file is listed by the This computer source");
        }
        SendMessageW(list, LB_SETCURSEL, 0, 0);
        SendMessageW(player, WM_COMMAND, MAKEWPARAM(IDC_PLAYER_STATIONS, LBN_SELCHANGE), reinterpret_cast<LPARAM>(list));
        SendDlgItemMessageW(player, IDC_PLAYER_ENQUEUE, BM_CLICK, 0, 0);
        pick(kSourceQueue);
        if (rows() != 1 || row(0) != L"1. " + stem) return Fail("Tag editor: the file is in the queue, named after its file");
        SendMessageW(list, LB_SETCURSEL, 0, 0);
        TagScript run;
        HWND editor{};
        run.Add("the menu opens", [&] {
            const HWND menu = OpenTagWindows().menu;
            if (!menu) return false;
            PostMessageW(menu, WM_KEYDOWN, VK_DOWN, 0); // the only item, Edit tags
            PostMessageW(menu, WM_KEYDOWN, VK_RETURN, 0);
            return true;
        });
        run.Add("the editor opens on the file of the row", [&] {
            editor = OpenTagWindows().editor;
            if (!editor) return false;
            if (text(editor, IDC_TAG_FILE) != song.wstring() || text(editor, IDC_TAG_TITLE) != L"Houdini") run.failure = "the editor opened on another file";
            return true;
        });
        run.Add("the title is changed, then Save", [&] {
            SetDlgItemTextW(editor, IDC_TAG_TITLE, L"Houdini (Radio Edit)");
            press(editor, IDOK);
            return true;
        });
        released = 0;
        const std::string problem = DriveTagWindows(run, [&] { SendMessageW(player, WM_CONTEXTMENU, reinterpret_cast<WPARAM>(list), static_cast<LPARAM>(-1)); });
        if (!verdict("Tag editor: from the menu of the Player", problem)) return false;
        tags::Info info;
        if (!readBack(info) || value(info, L"TITLE") != L"Houdini (Radio Edit)" || value(info, L"ARTIST") != L"Dua Lipa")
            return Fail("Tag editor: the file saved from the Player holds the new title");
        if (ItemText(dlg, IDC_STATUS) != TrFormat(L"Tags saved: %ls", song.filename().c_str()) || rows() != 1 || row(0) != L"1. Houdini (Radio Edit)" + dot + L"Dua Lipa")
            return Fail("Tag editor: the notice and the queue show the saved title and artist");
        SendDlgItemMessageW(player, IDC_PLAYER_ENQUEUE, BM_CLICK, 0, 0); // Clear
        pick(0);
    }
    std::printf("Player tags: the editor, its field window, closing, read-only file, errors and the menu of the Player verified on a real file.\n");
    return true;
}

// A radio announces its songs inside its stream: with auto-search on (the default) the service reads them, names the
// song after the station name and looks its lyrics up, whichever way the title is written.
bool RadioLyrics() {
    constexpr wchar_t kStation[] = L"https://radio.example.com/live.mp3", kSilent[] = L"https://radio.example.com/plain.mp3",
                      kDown[] = L"https://radio.example.com/down.mp3";
    karaoke::SetStreamPollMs(200);
    karaoke::Snapshot snapshot;
    const auto follow = [&](const wchar_t* station, DWORD timeoutMs, auto done) {
        return PumpUntil([&] {
            karaoke::ReportStream(station);
            karaoke::ReportPlayback(L"Radio Example", L"", L"", 5000, 0, true);
            snapshot = {};
            karaoke::Read(snapshot);
            return done();
        }, timeoutMs);
    };
    const auto lyricsOf = [&](const wchar_t* title, const wchar_t* line) {
        return snapshot.status == karaoke::Status::Synced && snapshot.mediaSource == karaoke::Timing::Player &&
               snapshot.media.title == title && !snapshot.lyrics.lines.empty() && snapshot.lyrics.lines[0].text == line;
    };
    const auto expect = [&](bool ok, const char* step) {
        if (ok) return true;
        std::fprintf(stderr, "Radio: status %d, title \"%ls\", artist \"%ls\", %d title requests, %d lyrics requests.\n",
                     static_cast<int>(snapshot.status), snapshot.media.title.c_str(), snapshot.media.artist.c_str(),
                     fakeWeb.radioRequests.load(), fakeWeb.lyricRequests.load());
        return Fail(step);
    };

    fakeWeb.radioSong = 1; // "Artist - Title": exact request
    if (!expect(follow(kStation, 10000, [&] { return lyricsOf(L"Get Lucky", L"Like the legend of the phoenix") && snapshot.media.artist == L"Daft Punk"; }),
                "radio: the song announced by the stream is named and its lyrics are found"))
        return false;
    fakeWeb.radioSong = 2; // artist and title in one field: free-text search
    if (!expect(follow(kStation, 10000, [&] { return lyricsOf(L"Adele Hello", L"Hello, it's me"); }),
                "radio: a new title brings the lyrics of the new song, found without an artist"))
        return false;
    fakeWeb.radioSong = 3; // "Title - Artist": the order is guessed wrong, the free-text results are read the other way
    if (!expect(follow(kStation, 10000, [&] { return lyricsOf(L"Daft Punk", L"We're up all night to get lucky"); }),
                "radio: \"Title - Artist\" found by reading the results the other way round"))
        return false;

    fakeWeb.radioSong = 0; // a radio whose stream carries no titles keeps its station name and is asked once
    const int lyrics = fakeWeb.lyricRequests, polls = fakeWeb.radioRequests;
    if (!expect(follow(kSilent, 8000, [&] { return fakeWeb.radioRequests > polls && snapshot.media.title == L"Radio Example"; }),
                "radio without titles: the station name stays"))
        return false;
    follow(kSilent, 2500, [] { return false; });
    if (!expect(fakeWeb.radioRequests == polls + 1 && fakeWeb.lyricRequests == lyrics && snapshot.media.title == L"Radio Example",
                "radio without titles: asked once, no lyrics search for a station name"))
        return false;

    fakeWeb.radioSong = -1; // unreachable radio: three tries, then left alone
    const int tries = fakeWeb.radioRequests;
    follow(kDown, 10000, [&] { return fakeWeb.radioRequests >= tries + 3; });
    follow(kDown, 2500, [] { return false; });
    if (!expect(fakeWeb.radioRequests == tries + 3, "radio that fails: three tries, then no more requests")) return false;

    karaoke::ReportStream(L"");
    karaoke::SetStreamPollMs(15000);
    fakeWeb.radioSong = 0;
    std::printf("Radio lyrics: three title formats followed, a radio without titles and a failing radio left alone (%d title requests, %d lyrics requests, none to the network).\n",
                fakeWeb.radioRequests.load(), fakeWeb.lyricRequests.load());
    return true;
}

// Update list on the TV source, against the fake lists and streams: Free-TV and iptv-org merged and tested, the result kept
// and shown again without the network; a topic keeps its category; a list of the user is updated, stopped and removed
// with its copy.
bool PlayerListUpdate(HWND dlg, HWND player, const wchar_t* slug, const std::filesystem::path& cacheFolder) {
    const auto status = [dlg] { return ItemText(dlg, IDC_STATUS); };
    const auto rows = [player] { return SendDlgItemMessageW(player, IDC_PLAYER_STATIONS, LB_GETCOUNT, 0, 0); };
    const auto rowText = [player](int index) {
        const HWND list = GetDlgItem(player, IDC_PLAYER_STATIONS);
        std::wstring text(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXTLEN, static_cast<WPARAM>(index), 0))) + 1, L'\0');
        text.resize(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data())))));
        return text;
    };
    const auto click = [player](int id) { SendDlgItemMessageW(player, id, BM_CLICK, 0, 0); };
    const auto button = [player] { return ItemText(player, IDC_PLAYER_UPDATE); };
    const auto chooseList = [player](const std::wstring& name) {
        const HWND combo = GetDlgItem(player, IDC_PLAYER_GENRE);
        const LRESULT index = SendMessageW(combo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(name.c_str()));
        if (index == CB_ERR) return false;
        SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        SendMessageW(player, WM_COMMAND, MAKEWPARAM(IDC_PLAYER_GENRE, CBN_SELCHANGE), reinterpret_cast<LPARAM>(combo));
        return true;
    };
    const auto updated = [](int kept, int dead, int duplicates) {
        return TrFormat(L"%d channels work; %d dead links and %d duplicates removed.", kept, dead, duplicates);
    };
    const auto userCopies = [&] {
        std::error_code error;
        int count = 0;
        for (const auto& file : std::filesystem::directory_iterator(cacheFolder / L"Checked", error))
            count += file.path().filename().wstring().starts_with(L"user_");
        return count;
    };
    const std::wstring dot = L"  \u00B7  ", country = Tr(iptv::FindCountry(slug)->name);

    const int streams = fakeWeb.streams;
    click(IDC_PLAYER_UPDATE);
    const bool running = button() == Tr(L"Stop") && status() == Tr(L"Downloading the lists…");
    if (!running || !PumpUntil([&] { return status() == updated(4, 4, 2); }, 5000) || button() != Tr(L"Update list") || rows() != 4 ||
        rowText(0) != L"One" + dot + Tr(L"Geo-blocked") || rowText(1) != L"Two" + dot + L"YouTube" ||
        rowText(2) != L"Four" + dot + Tr(L"Not 24/7") + dot + L"Movies" || rowText(3) != L"Eight" + dot + L"Kids" || fakeWeb.streams <= streams)
        return Fail("TV source: Update list merges Free-TV and iptv-org, tests every link and keeps once each channel that answers");
    std::string tested;
    if (!iptv::ReadChecked(slug, tested) || tested.find("https://tv.invalid/four.m3u8") == std::string::npos ||
        tested.find("five.m3u8") != std::string::npos)
        return Fail("TV source: the channels kept are written for the next opening");

    wchar_t today[64]{};
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, nullptr, nullptr, today, static_cast<int>(std::size(today)), nullptr);
    if (!chooseList(Tr(L"All countries")) || !PumpUntil([&] { return rows() == 3 && status() == TrFormat(L"%d channels.", 3); }, 3000))
        return Fail("TV source: a list that was never updated is read from Free-TV");
    const int calls = fakeWeb.calls;
    if (!chooseList(country) || !PumpUntil([&] { return rows() == 4 && status() == TrFormat(L"%d channels, tested on %ls.", 4, today); }, 3000) ||
        fakeWeb.calls != calls)
        return Fail("TV source: an updated list opens again with the channels tested, without the network");

    if (!chooseList(Tr(L"Music (English)")) || !PumpUntil([&] { return rows() == 1 && status() == TrFormat(L"%d channels.", 1); }, 3000))
        return Fail("TV source: the topic list before its update");
    click(IDC_PLAYER_UPDATE);
    if (!PumpUntil([&] { return status() == updated(2, 0, 1); }, 5000) || rows() != 2 || rowText(0) != L"Concert" ||
        rowText(1) != L"Hits" + dot + L"Music")
        return Fail("TV source: a topic update adds the iptv-org channels of its category, once each");

    const auto listFile = std::filesystem::absolute(L"maximus-iptv-update-" + std::to_wstring(GetCurrentProcessId()) + L".m3u8");
    std::ofstream(listFile) << "#EXTM3U\n#EXTINF:-1,Hits\nhttps://tv.invalid/hits.ts\n#EXTINF:-1,Slow\nhttps://tv.invalid/slow.ts\n"
                               "#EXTINF:-1,Gone\nhttps://radio.invalid/live\n";
    SetWindowTextW(GetDlgItem(player, IDC_PLAYER_URL), listFile.c_str());
    click(IDC_PLAYER_SAVE);
    const auto builtin = static_cast<LRESULT>(1 + iptv::Topics().size() + iptv::Countries().size());
    const auto listCount = [&] { return SendDlgItemMessageW(player, IDC_PLAYER_GENRE, CB_GETCOUNT, 0, 0) - builtin; };
    const bool added = PumpUntil([&] { return rows() == 3 && listCount() == 1; }, 3000) && IsWindowEnabled(GetDlgItem(player, IDC_PLAYER_REMOVE));
    click(IDC_PLAYER_UPDATE);
    click(IDC_PLAYER_UPDATE); // the slow link is still being tested
    const bool stopped = status() == Tr(L"Update stopped.") && button() == Tr(L"Update list");
    PumpUntil([] { return fakeWeb.inFlight == 0; }, 4000);
    PumpUntil([] { return false; }, 200);
    const bool untouched = rows() == 3 && userCopies() == 0 && status() == Tr(L"Update stopped.");
    click(IDC_PLAYER_UPDATE);
    const bool done = PumpUntil([&] { return status() == updated(2, 1, 0); }, 5000) && rows() == 2 && userCopies() == 1;
    click(IDC_PLAYER_REMOVE);
    const bool removed = listCount() == 0 && userCopies() == 0;
    std::filesystem::remove(listFile);
    if (!added || !stopped || !untouched || !done || !removed)
        return Fail("TV source: a list of the user is updated, a second click stops the update, its copy goes with the list");
    std::printf("Player IPTV update: Free-TV + iptv-org merged (9 links: 4 kept, 4 dead, 2 duplicates), reopened offline, topic "
                "category kept, user list updated, stopped and removed.\n");
    return true;
}

bool MediaPages(HWND dlg) {
    const FakeWebScope web;
    constexpr LRESULT kRadioChoices = 38; // favorites, popular, 26 genres, 6 decades, French and 3 regions
    const auto status = [dlg] { return ItemText(dlg, IDC_STATUS); };
    SendMessageW(dlg, WM_COMMAND, IDD_PLAYER, 0);
    const HWND player = GetDlgItem(dlg, IDD_PLAYER);
    if (!player || !IsWindowVisible(player) || SendDlgItemMessageW(player, IDC_PLAYER_GENRE, CB_GETCOUNT, 0, 0) != kRadioChoices ||
        IsWindowEnabled(GetDlgItem(player, IDC_PLAYER_STOP)) || IsWindowEnabled(GetDlgItem(player, IDC_PLAYER_POSITION)) ||
        ItemText(player, IDC_PLAYER_STATUS) != Tr(L"Paste a radio, stream or video link, open a file, or pick a station."))
        return Fail("idle Player page: genres, stop and position grayed out");
    for (const wchar_t* filter : {L"Favorites", L"French", L"Quebec", L"Canada", L"France", L"1980s", L"Classic rock", L"Ambient"})
        if (SendDlgItemMessageW(player, IDC_PLAYER_GENRE, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
                                reinterpret_cast<LPARAM>(Tr(filter))) == CB_ERR)
            return Fail("radio: missing favorites, language, region, decade or genre");
    // Real video panel: large enough for the YouTube player, not for Twitch (which uses the video window).
    const HWND panel = GetDlgItem(player, IDC_PLAYER_VIDEO);
    RECT panelBox{};
    GetClientRect(panel, &panelBox);
    const int panelDpi = static_cast<int>(GetDpiForWindow(panel));
    const online::Viewport panelSize{MulDiv(panelBox.right, 96, panelDpi), MulDiv(panelBox.bottom, 96, panelDpi)};
    std::printf("Player video panel: %d x %d DIP.\n", panelSize.width, panelSize.height);
    if (!online::FitsPanel(online::Service::YouTube, panelSize, true) || online::FitsPanel(online::Service::Twitch, panelSize, true))
        return Fail("video panel: YouTube embedded, Twitch in the video window");
    const HWND url = GetDlgItem(player, IDC_PLAYER_URL);
    SetWindowTextW(url, L"");
    SetFocus(url);
    SendMessageW(dlg, WM_COMMAND, IDOK, 0);
    if (status() != Tr(L"Enter a link or choose a station.") || GetFocus() != url) return Fail("empty link refused by the player");
    SetWindowTextW(url, L"ftp://exemple.com/radio.mp3");
    SendMessageW(dlg, WM_COMMAND, IDOK, 0);
    if (status() != Tr(L"Unsupported link: use http, https or a file.") || IsWindowEnabled(GetDlgItem(player, IDC_PLAYER_STOP)))
        return Fail("ftp link refused by the player");

    const HWND source = GetDlgItem(player, IDC_PLAYER_SOURCE);
    const auto pick = [&](int index) {
        SendMessageW(source, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        SendMessageW(player, WM_COMMAND, MAKEWPARAM(IDC_PLAYER_SOURCE, CBN_SELCHANGE), reinterpret_cast<LPARAM>(source));
    };
    const auto shown = [player](int id) { return IsWindowVisible(GetDlgItem(player, id)) != FALSE; };
    const auto rows = [player] { return SendDlgItemMessageW(player, IDC_PLAYER_STATIONS, LB_GETCOUNT, 0, 0); };
    if (SendMessageW(source, CB_GETCOUNT, 0, 0) != kSourceCount || SendMessageW(source, CB_GETCURSEL, 0, 0) != 0)
        return Fail("twelve player sources, radio by default");
    if (!shown(IDC_PLAYER_RECORD) || shown(IDC_PLAYER_SUBTITLES) || IsWindowEnabled(GetDlgItem(player, IDC_PLAYER_RECORD)))
        return Fail("Radio shows Record, disabled until a station is playing");
    SetWindowTextW(url, L"https://radio.exemple.com/live.mp3");
    SendDlgItemMessageW(player, IDC_PLAYER_ENQUEUE, BM_CLICK, 0, 0);
    if (status() != TrFormat(L"“%ls” added to the queue.", L"live")) return Fail("link added to the queue");
    pick(kSourceQueue);
    if (shown(IDC_PLAYER_GENRE) || !shown(IDC_PLAYER_REMOVE) || rows() != 1 || !IsWindowEnabled(GetDlgItem(player, IDC_PLAYER_SAVE)))
        return Fail("queue source: one item, Save enabled");
    SendDlgItemMessageW(player, IDC_PLAYER_ENQUEUE, BM_CLICK, 0, 0); // Clear
    if (rows() != 0 || status() != Tr(L"The queue is empty.") || IsWindowEnabled(GetDlgItem(player, IDC_PLAYER_SAVE)))
        return Fail("queue emptied");
    // Free-TV lists are read from the project, here the fake web; the copies kept for offline use go to a private folder.
    const auto cacheFolder = std::filesystem::absolute(L"maximus-iptv-cache-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ignored;
    std::filesystem::remove_all(cacheFolder, ignored);
    iptv::SetCacheDirectory(cacheFolder);
    struct CacheScope {
        std::filesystem::path folder;
        ~CacheScope() {
            iptv::SetCacheDirectory({});
            std::error_code ignore;
            std::filesystem::remove_all(folder, ignore);
        }
    } cacheScope{cacheFolder};
    const auto comboText = [&](WPARAM index) {
        const HWND combo = GetDlgItem(player, IDC_PLAYER_GENRE);
        std::wstring text(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(combo, CB_GETLBTEXTLEN, index, 0))) + 1, L'\0');
        text.resize(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(combo, CB_GETLBTEXT, index, reinterpret_cast<LPARAM>(text.data())))));
        return text;
    };
    const auto chosenList = [&] { return comboText(static_cast<WPARAM>(SendDlgItemMessageW(player, IDC_PLAYER_GENRE, CB_GETCURSEL, 0, 0))); };
    const auto rowText = [&](int index) {
        const HWND list = GetDlgItem(player, IDC_PLAYER_STATIONS);
        std::wstring text(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXTLEN, static_cast<WPARAM>(index), 0))) + 1, L'\0');
        text.resize(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data())))));
        return text;
    };
    const auto chooseList = [&](const std::wstring& name) {
        const HWND combo = GetDlgItem(player, IDC_PLAYER_GENRE);
        const LRESULT index = SendMessageW(combo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(name.c_str()));
        if (index == CB_ERR) return false;
        SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        SendMessageW(player, WM_COMMAND, MAKEWPARAM(IDC_PLAYER_GENRE, CBN_SELCHANGE), reinterpret_cast<LPARAM>(combo));
        return true;
    };
    const auto storedList = [] {
        wchar_t value[64]{};
        DWORD size = sizeof(value);
        return RegGetValueW(HKEY_CURRENT_USER, L"Software\\MaximusAudio\\Player", L"IptvList", RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS
                   ? std::wstring(value) : std::wstring();
    };
    const auto channelsShown = [&](int count) { return rows() == count && status() == TrFormat(L"%d channels.", count); };
    const LRESULT firstCountry = 1 + static_cast<LRESULT>(iptv::Topics().size());
    const LRESULT builtinLists = firstCountry + static_cast<LRESULT>(iptv::Countries().size());

    pick(1);
    const iptv::Country* home = iptv::HomeCountry();
    if (shown(IDC_PLAYER_RECORD) || !shown(IDC_PLAYER_SUBTITLES))
        return Fail("TV restores the subtitle control instead of Record");
    const auto enabled = [player](int id) { return IsWindowEnabled(GetDlgItem(player, id)) != FALSE; };
    if (SendDlgItemMessageW(player, IDC_PLAYER_GENRE, CB_GETCOUNT, 0, 0) != builtinLists ||
        chosenList() != (home ? Tr(home->name) : Tr(L"All countries")) || ItemText(player, IDC_PLAYER_REMOVE) != Tr(L"Remove list") ||
        enabled(IDC_PLAYER_REMOVE) || !shown(IDC_PLAYER_UPDATE) || shown(IDC_PLAYER_FIND) || !enabled(IDC_PLAYER_UPDATE) ||
        ItemText(player, IDC_PLAYER_UPDATE) != Tr(L"Update list") ||
        !storedList().empty() || comboText(0) != Tr(L"All countries") || comboText(firstCountry) != Tr(L"Albania") ||
        comboText(static_cast<WPARAM>(builtinLists - 1)) != Tr(L"Venezuela"))
        return Fail("TV source: all, topics, then countries by name, user's country selected without storing anything, Update in place of Search");
    if (!PumpUntil([&] { return channelsShown(3); }, 3000)) return Fail("TV source: the list of the user's country is read at once");

    // Private list for this test, in the redirected registry. The .invalid addresses must not be probed.
    const auto listFile = std::filesystem::absolute(L"maximus-iptv-" + std::to_wstring(GetCurrentProcessId()) + L".m3u8");
    if (std::filesystem::exists(listFile)) return Fail("test list name already in use");
    const auto import = [&] {
        SetWindowTextW(url, listFile.c_str());
        SendDlgItemMessageW(player, IDC_PLAYER_SAVE, BM_CLICK, 0, 0);
    };
    const auto listCount = [&] { return SendDlgItemMessageW(player, IDC_PLAYER_GENRE, CB_GETCOUNT, 0, 0) - builtinLists; };
    std::ofstream(listFile) << "<html>Pas une liste</html>\n";
    import();
    const bool refused = PumpUntil([&] { return status() == Tr(L"This playlist contains no playable link."); }, 3000);
    pick(kSourceQueue);
    pick(1); // reread the persisted lists: the failure must not have created an entry
    const bool notSaved = listCount() == 0;
    std::ofstream(listFile) << "#EXTM3U\n#EXTINF:-1,Radio test\nhttps://radio.invalid/live\n";
    import();
    const bool accepted = PumpUntil([&] { return rows() == 1 && listCount() == 1; }, 3000) && enabled(IDC_PLAYER_REMOVE);
    SendDlgItemMessageW(player, IDC_PLAYER_TEST_LINK, BM_CLICK, 0, 0);
    const bool readable = PumpUntil([&] { return status() == Tr(L"The file is readable. Playback depends on its format."); }, 3000);
    SendDlgItemMessageW(player, IDC_PLAYER_REMOVE, BM_CLICK, 0, 0);
    std::filesystem::remove(listFile);
    if (!refused || !notSaved || !accepted || !readable || listCount() != 0)
        return Fail("transactional IPTV import and check of the single chosen link");

    // A country list: names without markers, the markers spelled out, no group (it would repeat the country).
    const wchar_t* const otherSlug = home && !wcscmp(home->slug, L"japan") ? L"italy" : L"japan";
    const wchar_t* const unreadSlug = home && !wcscmp(home->slug, L"somalia") ? L"chad" : L"somalia";
    const std::wstring dot = L"  \u00B7  ", geo = Tr(L"Geo-blocked");
    if (!chooseList(Tr(iptv::FindCountry(otherSlug)->name)) || !PumpUntil([&] { return channelsShown(3); }, 3000) ||
        rowText(0) != L"One" + dot + geo || rowText(1) != L"Two" + dot + L"YouTube" ||
        rowText(2) != L"Three" + dot + geo + L", " + Tr(L"SD") + L", Dailymotion" ||
        storedList() != std::wstring(L"free-tv:") + otherSlug)
        return Fail("TV source: a country list shows clean names and the markers spelled out, and the choice is stored");
    std::string saved;
    if (!iptv::ReadCache(otherSlug, saved) || !saved.starts_with("#EXTM3U x-tvg-url=")) return Fail("TV source: the list read is kept for offline use");

    if (!chooseList(Tr(L"Music (English)")) || !PumpUntil([&] { return channelsShown(1); }, 3000) || rowText(0) != L"Concert" ||
        storedList() != L"free-tv:zz_music_en" || enabled(IDC_PLAYER_REMOVE) ||
        !iptv::ReadCache(L"zz_music_en", saved) || listCount() != 0)
        return Fail("TV source: a topic is a built-in list with its own selection and offline copy");
    const auto savedTopic = [&] {
        return rows() == 1 && rowText(0) == L"Concert" && status() == TrFormat(L"%d channels (saved copy: the list could not be updated).", 1);
    };
    fakeWeb.empty = true;
    chooseList(Tr(L"Music (English)")); // opened again: read again
    const bool recovered = PumpUntil(savedTopic, 3000);
    fakeWeb.empty = false;
    std::string afterUpdate;
    if (!recovered || !iptv::ReadCache(L"zz_music_en", afterUpdate) || afterUpdate != saved)
        return Fail("TV source: an invalid topic list does not replace the last usable copy");
    pick(kSourceQueue);
    fakeWeb.down = true;
    pick(1);
    const bool restored = chosenList() == Tr(L"Music (English)") && PumpUntil(savedTopic, 3000);
    fakeWeb.down = false;
    if (!restored) return Fail("TV source: the selected topic reopens from its own cache offline");

    // The list of every country adds the group of each channel.
    if (!chooseList(Tr(L"All countries")) || !PumpUntil([&] { return channelsShown(3); }, 3000) ||
        rowText(0) != L"One" + dot + geo + dot + L"Testland" || rowText(2) != L"Three" + dot + geo + L", " + Tr(L"SD") + L", Dailymotion" + dot + L"Otherland" ||
        storedList() != L"free-tv:all")
        return Fail("TV source: the list of every country shows the group of each channel");

    // A Free-TV list is read again each time it is opened; without the project, the copy kept answers.
    const int requests = fakeWeb.tvRequests;
    chooseList(Tr(L"All countries"));
    if (!PumpUntil([&] { return fakeWeb.tvRequests == requests + 1 && channelsShown(3); }, 3000) || listCount() != 0)
        return Fail("TV source: a list opened again is read again");
    fakeWeb.down = true;
    chooseList(Tr(L"All countries"));
    const bool copy = PumpUntil([&] { return rows() == 3 && status() == TrFormat(L"%d channels (saved copy: the list could not be updated).", 3); }, 3000);
    const bool refusedOffline = chooseList(Tr(iptv::FindCountry(unreadSlug)->name)) &&
                                PumpUntil([&] { return rows() == 0 && status() == TrFormat(L"Playlist unavailable (0x%08lX).", static_cast<unsigned long>(kCannotConnect)); }, 3000);
    fakeWeb.down = false;
    if (!copy || !refusedOffline) return Fail("TV source: the saved copy replaces a list that cannot be read, a list never read has none");
    if (!chooseList(Tr(iptv::FindCountry(unreadSlug)->name)) || !PumpUntil([&] { return channelsShown(3); }, 3000))
        return Fail("TV source: the list is read again once the project answers");
    if (!PlayerListUpdate(dlg, player, unreadSlug, cacheFolder)) return false;
    pick(2);
    if (shown(IDC_PLAYER_GENRE) || shown(IDC_PLAYER_REMOVE) ||
        ItemText(player, IDC_PLAYER_NOTE) !=
            TrFormat(L"Official %ls player; search with or without a key (Settings). Nothing is downloaded or recorded.", L"YouTube"))
        return Fail("YouTube source: official player, no genre and no Remove");
    pick(4);
    if (!shown(IDC_PLAYER_GENRE) || SendDlgItemMessageW(player, IDC_PLAYER_GENRE, CB_GETCOUNT, 0, 0) != 3)
        return Fail("Twitch source: channels, clips and videos");
    pick(0);
    if (!shown(IDC_PLAYER_GENRE) || !shown(IDC_PLAYER_REMOVE) || SendDlgItemMessageW(player, IDC_PLAYER_GENRE, CB_GETCOUNT, 0, 0) != kRadioChoices ||
        !shown(IDC_PLAYER_FIND) || !shown(IDC_PLAYER_UPDATE))
        return Fail("back to the radio source");
    if (!PlayerSearch(dlg, player)) return false;
    if (!PlayerCatalogs(dlg, player)) return false;
    if (!PlayerNetwork(dlg, player)) return false;
    if (!PlayerLocal(dlg, player)) return false;
    if (!PlayerTags(dlg, player)) return false;

    SendMessageW(dlg, WM_COMMAND, IDD_KARAOKE, 0);
    const HWND karaoke = GetDlgItem(dlg, IDD_KARAOKE);
    if (!karaoke || !IsWindowVisible(karaoke) || IsWindowVisible(player) || !GetDlgItem(karaoke, IDC_KARAOKE_LYRICS) ||
        !karaoke::Running() || IsDlgButtonChecked(karaoke, IDC_KARAOKE_AUTO) != BST_CHECKED || !karaoke::AutoSearch() ||
        IsDlgButtonChecked(karaoke, IDC_KARAOKE_SHOW) != BST_CHECKED || IsWindowEnabled(GetDlgItem(karaoke, IDC_KARAOKE_RESTART)))
        return Fail("Karaoke page: service started, automatic search on by default");
    if (!RadioLyrics()) return false;
    const HWND themes = GetDlgItem(karaoke, IDC_KARAOKE_THEME), motions = GetDlgItem(karaoke, IDC_KARAOKE_MOTION);
    if (!themes || !motions || SendMessageW(themes, CB_GETCOUNT, 0, 0) != lyricslook::kThemeCount ||
        SendMessageW(motions, CB_GETCOUNT, 0, 0) != lyricslook::kMotionCount ||
        SendMessageW(themes, CB_GETCURSEL, 0, 0) != static_cast<int>(karaoke::LyricsTheme()) ||
        SendMessageW(motions, CB_GETCURSEL, 0, 0) != static_cast<int>(karaoke::LyricsMotion()) ||
        IsDlgButtonChecked(karaoke, IDC_KARAOKE_HIGHLIGHT) != BST_CHECKED || !karaoke::LyricsHighlight())
        return Fail("Karaoke page: every lyrics theme and animation listed, the current choice selected");
    SendMessageW(themes, CB_SETCURSEL, static_cast<int>(lyricslook::Theme::Neon), 0);
    SendMessageW(karaoke, WM_COMMAND, MAKEWPARAM(IDC_KARAOKE_THEME, CBN_SELCHANGE), reinterpret_cast<LPARAM>(themes));
    const bool themeSaved = karaoke::LyricsTheme() == lyricslook::Theme::Neon && status() == TrFormat(L"Lyrics theme “%ls” saved.", Tr(L"Neon"));
    SendMessageW(motions, CB_SETCURSEL, static_cast<int>(lyricslook::Motion::Ball), 0);
    SendMessageW(karaoke, WM_COMMAND, MAKEWPARAM(IDC_KARAOKE_MOTION, CBN_SELCHANGE), reinterpret_cast<LPARAM>(motions));
    const bool motionSaved =
        karaoke::LyricsMotion() == lyricslook::Motion::Ball && status() == TrFormat(L"Lyrics animation “%ls” saved.", Tr(L"Bouncing ball"));
    SendDlgItemMessageW(karaoke, IDC_KARAOKE_HIGHLIGHT, BM_CLICK, 0, 0);
    const bool highlightOff = !karaoke::LyricsHighlight() && status() == Tr(L"The whole line keeps a single color.");
    SendDlgItemMessageW(karaoke, IDC_KARAOKE_HIGHLIGHT, BM_CLICK, 0, 0);
    if (!themeSaved || !motionSaved || !highlightOff || !karaoke::LyricsHighlight())
        return Fail("Karaoke page: a theme, an animation and the highlight are saved when chosen");
    karaoke::SetLyricsTheme(lyricslook::kDefaultTheme);
    karaoke::SetLyricsMotion(lyricslook::kDefaultMotion);
    SetDlgItemTextW(karaoke, IDC_KARAOKE_TITLE, L"");
    SetFocus(GetDlgItem(karaoke, IDC_KARAOKE_TITLE));
    SendMessageW(dlg, WM_COMMAND, IDOK, 0);
    if (status() != Tr(L"Enter the song title.")) return Fail("lyrics search without a title refused");

    if (VisualizerOverlayVisible() || FloatingVisualizer()) return Fail("floating view opened before the request");
    SendDlgItemMessageW(karaoke, IDC_VIS_OVERLAY, BM_CLICK, 0, 0);
    const HWND floating = FloatingVisualizer();
    if (!VisualizerOverlayVisible() || !floating || IsDlgButtonChecked(karaoke, IDC_VIS_OVERLAY) != BST_CHECKED ||
        status() != Tr(L"The visualizer stays on top of all windows."))
        return Fail("floating visualizer on top");
    SendMessageW(dlg, WM_COMMAND, IDD_VISUALIZER, 0);
    if (IsDlgButtonChecked(GetDlgItem(dlg, IDD_VISUALIZER), IDC_VIS_OVERLAY) != BST_CHECKED)
        return Fail("floating view checkbox synchronized across pages");
    SendDlgItemMessageW(GetDlgItem(dlg, IDD_VISUALIZER), IDC_VIS_OVERLAY, BM_CLICK, 0, 0);
    if (VisualizerOverlayVisible() || IsWindow(floating)) return Fail("closing the floating visualizer");
    return true;
}

int settingsOpacity = 100;
WPARAM settingsButton = IDCANCEL;
bool settingsLive = false;
bool settingsLanguages = false;
bool expectedPlayerOptions = true;
DWORD expectedSettingsLanguage = 0; // Automatic
DWORD chosenSettingsLanguage = 0;

DWORD LanguageChoiceOf(std::wstring_view tag) {
    for (DWORD i = 0; i < LanguageChoiceCount(); ++i)
        if (LanguageChoiceTag(i) == tag) return i;
    return 0;
}

// One row per language choice, in choice order, with type-ahead. A list padded to the largest supported number of
// catalogs must open inside the screen, with the current choice in view.
bool LanguageList(HWND window) {
    const HWND combo = GetDlgItem(window, IDC_SET_LANGUAGE);
    const DWORD choices = LanguageChoiceCount();
    if (SendMessageW(combo, CB_GETCOUNT, 0, 0) != static_cast<LRESULT>(choices)) return false;
    for (DWORD i = 0; i < choices; ++i) {
        wchar_t label[128]{};
        if (SendMessageW(combo, CB_GETLBTEXT, i, reinterpret_cast<LPARAM>(label)) <= 0 || std::wstring_view(label) != LanguageLabel(i))
            return false;
    }
    const WPARAM current = static_cast<WPARAM>(SendMessageW(combo, CB_GETCURSEL, 0, 0));
    SetFocus(combo);
    SendMessageW(combo, CB_SETCURSEL, 0, 0);
    const wchar_t initial = LanguageLabel(choices - 1)[0];
    DWORD expected = choices - 1;
    for (DWORD i = 1; i < choices; ++i)
        if (towlower(LanguageLabel(i)[0]) == towlower(initial)) {
            expected = i;
            break;
        }
    SendMessageW(combo, WM_CHAR, initial, 0);
    const bool typeAhead = SendMessageW(combo, CB_GETCURSEL, 0, 0) == static_cast<LRESULT>(expected);

    for (DWORD i = choices; i < kMaxLanguageChoices; ++i) SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Language"));
    SendMessageW(combo, CB_SETCURSEL, kMaxLanguageChoices - 1, 0);
    SendMessageW(combo, CB_SHOWDROPDOWN, TRUE, 0);
    COMBOBOXINFO info{sizeof(info)};
    GetComboBoxInfo(combo, &info);
    bool inView = false;
    if (info.hwndList && PumpUntil([&] { return IsWindowVisible(info.hwndList) != FALSE; }, 1000)) {
        RECT list{}, client{}, row{};
        MONITORINFO monitor{sizeof(monitor)};
        GetWindowRect(info.hwndList, &list);
        GetClientRect(info.hwndList, &client);
        GetMonitorInfoW(MonitorFromWindow(combo, MONITOR_DEFAULTTONEAREST), &monitor);
        inView = SendMessageW(info.hwndList, LB_GETITEMRECT, kMaxLanguageChoices - 1, reinterpret_cast<LPARAM>(&row)) != LB_ERR &&
                 row.top >= 0 && row.bottom <= client.bottom && list.left >= monitor.rcMonitor.left &&
                 list.top >= monitor.rcMonitor.top && list.right <= monitor.rcMonitor.right && list.bottom <= monitor.rcMonitor.bottom;
    }
    SendMessageW(combo, CB_SHOWDROPDOWN, FALSE, 0);
    while (static_cast<DWORD>(SendMessageW(combo, CB_GETCOUNT, 0, 0)) > choices) SendMessageW(combo, CB_DELETESTRING, choices, 0);
    SendMessageW(combo, CB_SETCURSEL, current, 0);
    return typeAhead && inView;
}

void CALLBACK DriveSettings(HWND, UINT, UINT_PTR id, DWORD) {
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM timer) -> BOOL {
        wchar_t type[16]{};
        GetClassNameW(window, type, ARRAYSIZE(type));
        const HWND slider = GetDlgItem(window, IDC_SET_OPACITY);
        if (wcscmp(type, L"#32770") || GetWindow(window, GW_OWNER) != active || !slider) return TRUE;
        KillTimer(nullptr, static_cast<UINT_PTR>(timer));
        SendMessageW(slider, TBM_SETPOS, TRUE, settingsOpacity);
        SendMessageW(window, WM_HSCROLL, MAKEWPARAM(TB_THUMBPOSITION, settingsOpacity), reinterpret_cast<LPARAM>(slider));
        const bool layered = (GetWindowLongPtrW(active, GWL_EXSTYLE) & WS_EX_LAYERED) != 0;
        BYTE alpha = 0;
        DWORD flags = 0;
        settingsLive = settingsOpacity == 100 ? !layered
                                              : layered && GetLayeredWindowAttributes(active, nullptr, &alpha, &flags) &&
                                                    (flags & LWA_ALPHA) && alpha == MulDiv(settingsOpacity, 255, 100);
        const auto masked = [window] {
            return SendDlgItemMessageW(window, IDC_SET_YOUTUBE, EM_GETPASSWORDCHAR, 0, 0) != 0 &&
                   SendDlgItemMessageW(window, IDC_SET_SC_SECRET, EM_GETPASSWORDCHAR, 0, 0) != 0 &&
                   SendDlgItemMessageW(window, IDC_SET_TWITCH_SECRET, EM_GETPASSWORDCHAR, 0, 0) != 0;
        };
        settingsLive &= masked();
        SendDlgItemMessageW(window, IDC_SET_SHOW_KEYS, BM_CLICK, 0, 0);
        settingsLive &= !SendDlgItemMessageW(window, IDC_SET_YOUTUBE, EM_GETPASSWORDCHAR, 0, 0) &&
                        !SendDlgItemMessageW(window, IDC_SET_SC_SECRET, EM_GETPASSWORDCHAR, 0, 0) &&
                        !SendDlgItemMessageW(window, IDC_SET_TWITCH_SECRET, EM_GETPASSWORDCHAR, 0, 0);
        for (const int id : {IDC_SET_SIDECARS, IDC_SET_KEYLESS_SEARCH}) {
            settingsLive &= (IsDlgButtonChecked(window, id) == BST_CHECKED) == expectedPlayerOptions;
            SendDlgItemMessageW(window, id, BM_CLICK, 0, 0);
        }
        settingsLive &= SendDlgItemMessageW(window, IDC_SET_CONVERSION, CB_GETCURSEL, 0, 0) == (expectedPlayerOptions ? 0 : 2);
        SendDlgItemMessageW(window, IDC_SET_CONVERSION, CB_SETCURSEL, expectedPlayerOptions ? 2 : 0, 0);
        settingsLive &= SendDlgItemMessageW(window, IDC_SET_LANGUAGE, CB_GETCURSEL, 0, 0) ==
                        static_cast<LRESULT>(expectedSettingsLanguage);
        settingsLanguages = true;
        SendDlgItemMessageW(window, IDC_SET_LANGUAGE, CB_SETCURSEL, static_cast<WPARAM>(chosenSettingsLanguage), 0);
        PostMessageW(window, WM_COMMAND, MAKEWPARAM(settingsButton, BN_CLICKED), 0);
        return FALSE;
    }, static_cast<LPARAM>(id));
}

bool SettingsWindow(HWND dlg) {
    const auto open = [dlg](int opacity, WPARAM button) {
        settingsOpacity = opacity;
        settingsButton = button;
        settingsLive = false;
        const UINT_PTR timer = SetTimer(nullptr, 0, 50, DriveSettings);
        SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDC_SETTINGS, BN_CLICKED), reinterpret_cast<LPARAM>(GetDlgItem(dlg, IDC_SETTINGS)));
        KillTimer(nullptr, timer);
        return settingsLive;
    };
    const auto layered = [dlg] { return (GetWindowLongPtrW(dlg, GWL_EXSTYLE) & WS_EX_LAYERED) != 0; };
    const auto saved = [] {
        DWORD value = 0, size = sizeof(value);
        return RegGetValueW(HKEY_CURRENT_USER, L"Software\\MaximusAudio\\Studio", L"Opacity", RRF_RT_REG_DWORD, nullptr, &value,
                            &size) == ERROR_SUCCESS ? static_cast<int>(value) : -1;
    };
    if (layered() || saved() != -1) return Fail("main window opaque by default");
    {
        const auto unpackaged = pages::DefaultPlaybackPreferences(false), packaged = pages::DefaultPlaybackPreferences(true);
        if (!unpackaged.sidecarSubtitles || !unpackaged.keylessSearch || !packaged.sidecarSubtitles || packaged.keylessSearch)
            return Fail("playback options: nearby subtitles on everywhere, search without a key off in the Store app only");
    }
    const std::wstring currentLanguage(CurrentUiLanguage());
    chosenSettingsLanguage = LanguageChoiceOf(currentLanguage == L"fr" ? L"en" : L"fr");
    if (!chosenSettingsLanguage) return Fail("the French catalog is not embedded");
    if (!open(50, IDCANCEL) || layered() || saved() != -1) return Fail("opacity applied live, then canceled");
    if (!settingsLanguages) return Fail("language list: one row per choice, type-ahead, 64 rows opened inside the screen");
    if (!open(70, IDOK) || !layered() || saved() != 70) return Fail("opacity saved by OK");
    expectedSettingsLanguage = chosenSettingsLanguage;
    if (CurrentLanguageChoice() != expectedSettingsLanguage || CurrentUiLanguage() != currentLanguage)
        return Fail("changing the language must not interrupt the studio");
    expectedPlayerOptions = false;
    SendMessageW(dlg, WM_COMMAND, IDD_PLAYER, 0);
    const HWND player = GetDlgItem(dlg, IDD_PLAYER), source = GetDlgItem(player, IDC_PLAYER_SOURCE);
    if (!online::ReadSecret(online::kYouTubeKey).empty()) return Fail("the test service must not have a key");
    SendMessageW(source, CB_SETCURSEL, 2, 0); // YouTube
    SendMessageW(player, WM_COMMAND, MAKEWPARAM(IDC_PLAYER_SOURCE, CBN_SELCHANGE), reinterpret_cast<LPARAM>(source));
    SetDlgItemTextW(player, IDC_PLAYER_SEARCH, L"test");
    SendDlgItemMessageW(player, IDC_PLAYER_FIND, BM_CLICK, 0, 0);
    const auto keyRequired = TrFormat(L"No %ls key. Add one in Settings or allow search without a key.", L"YouTube");
    if (!PumpUntil([&] { return ItemText(dlg, IDC_STATUS) == keyRequired; }, 3000))
        return Fail("keyless search disabled: no access to the site, no browser");
    if (!open(100, IDOK) || layered() || saved() != 100) return Fail("back to an opaque window");
    ReloadUiLanguage();
    if (CurrentUiLanguage() == currentLanguage) return Fail("language applied by the next studio");
    SetUiLanguage(currentLanguage);
    // Safeguard: the rest of the test writes settings, never into the real registry.
    HKEY real = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_QUERY_VALUE, &real) == ERROR_SUCCESS) {
        RegCloseKey(real);
        return Fail("isolated registry lost after the Settings window");
    }
    return true;
}

// ---------------------------------------------------------------- Frame: resizing, page host and Maximus button
constexpr int kStudioPages[] = {IDD_SOUND, IDD_SPATIAL, IDD_EFFECTS, IDD_MIXER, IDD_VISUALIZER, IDD_DEVICES, IDD_PLAYER, IDD_KARAOKE};

RECT RectIn(HWND parent, HWND child) {
    RECT r{};
    GetWindowRect(child, &r);
    MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&r), 2);
    return r;
}

bool Within(const RECT& inner, const RECT& outer) {
    return inner.left >= outer.left && inner.top >= outer.top && inner.right <= outer.right && inner.bottom <= outer.bottom;
}

// Neighbors may touch; one pixel of rounding is tolerated.
bool Apart(const RECT& a, const RECT& b) {
    return a.right <= b.left + 1 || b.right <= a.left + 1 || a.bottom <= b.top + 1 || b.bottom <= a.top + 1;
}

// Distances from the right and bottom edges of the client area to the controls that stretch or stay glued there.
std::vector<LONG> EdgeDistances(HWND dlg) {
    RECT client{};
    GetClientRect(dlg, &client);
    const auto at = [dlg](int id) { return RectIn(dlg, GetDlgItem(dlg, id)); };
    return {client.right - at(IDC_SECTION).right,   client.right - at(IDC_PAGE_HOST).right, client.bottom - at(IDC_PAGE_HOST).bottom,
            client.right - at(IDC_STATUS).right,    client.bottom - at(IDC_STATUS).bottom,  client.right - at(IDC_POWER).right,
            client.right - at(IDC_SETTINGS).right};
}

bool TabsFit(HWND dlg) {
    HWND nav = GetDlgItem(dlg, IDC_SECTION);
    RECT strip{}, tab{};
    GetClientRect(nav, &strip);
    if (TabCtrl_GetItemCount(nav) != std::size(kStudioPages) || TabCtrl_GetRowCount(nav) != 1) return false;
    LONG previous = 0;
    for (int i = 0; i < TabCtrl_GetItemCount(nav); ++i) {
        if (!TabCtrl_GetItemRect(nav, i, &tab) || tab.left < previous || tab.right > strip.right || tab.bottom > strip.bottom) return false;
        previous = tab.right;
    }
    return true;
}

// Empty when the header, the tabs, the page host and the status line are in place at the current size.
std::string FrameProblem(HWND dlg, const std::vector<LONG>& edges) {
    RECT client{};
    GetClientRect(dlg, &client);
    const auto at = [dlg](int id) { return RectIn(dlg, GetDlgItem(dlg, id)); };
    const RECT brand = at(IDC_BRAND), title = at(IDC_PAGE_TITLE), power = at(IDC_POWER), gear = at(IDC_SETTINGS), tabs = at(IDC_SECTION),
               host = at(IDC_PAGE_HOST), status = at(IDC_STATUS);
    for (const RECT* r : {&brand, &title, &power, &gear, &tabs, &host, &status})
        if (!Within(*r, client)) return "a control of the frame leaves the window";
    for (const RECT* header : {&brand, &title, &power, &gear})
        if (!Apart(*header, tabs)) return "the header overlaps the tabs";
    if (!Apart(brand, power) || !Apart(brand, gear) || !Apart(title, power) || !Apart(title, gear) || !Apart(power, gear) ||
        !Apart(tabs, host) || !Apart(host, status))
        return "overlapping controls of the frame";
    const auto now = EdgeDistances(dlg);
    for (size_t i = 0; i < now.size(); ++i)
        if (std::abs(now[i] - edges[i]) > 2) return "a stretched or glued control drifts from its edge";
    return TabsFit(dlg) ? std::string() : std::string("tabs on several rows, overlapping or outside the strip");
}

// Every page that exists, shown or not, has the rectangle of the page host.
std::string PageGeometry(HWND dlg) {
    const RECT host = RectIn(dlg, GetDlgItem(dlg, IDC_PAGE_HOST));
    for (const int id : kStudioPages) {
        HWND page = GetDlgItem(dlg, id);
        const RECT r = page ? RectIn(dlg, page) : host;
        if (!EqualRect(&r, &host)) return "page " + std::to_string(id) + " is not on the page host";
    }
    return {};
}

// No visible control extends beyond the page that holds it.
bool ControlsInside(HWND page) {
    struct Bounds {
        RECT area;
        bool inside;
    } bounds{{}, true};
    GetClientRect(page, &bounds.area);
    MapWindowPoints(page, nullptr, reinterpret_cast<POINT*>(&bounds.area), 2);
    EnumChildWindows(page, [](HWND child, LPARAM param) -> BOOL {
        auto& bounds = *reinterpret_cast<Bounds*>(param);
        RECT r{};
        if (IsWindowVisible(child) && GetWindowRect(child, &r) && r.right > r.left && r.bottom > r.top && !Within(r, bounds.area))
            bounds.inside = false;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&bounds));
    return bounds.inside;
}

// A themed child (group box caption, check box) asks its parent for the background through a DC whose origin is moved to
// the child: the pixels must be those of the window background at the same place, whatever the size of the window.
std::string BackdropBehindChildren(HWND dlg, HWND page) {
    using ParentBackground = HRESULT(WINAPI*)(HWND, HDC, const RECT*);
    const auto draw = reinterpret_cast<ParentBackground>(GetProcAddress(LoadLibraryW(L"uxtheme.dll"), "DrawThemeParentBackground"));
    RECT client{};
    GetClientRect(dlg, &client);
    HDC screen = GetDC(dlg);
    HDC whole = CreateCompatibleDC(screen), part = CreateCompatibleDC(screen);
    HBITMAP wholeImage = CreateCompatibleBitmap(screen, client.right, client.bottom);
    HBITMAP partImage = CreateCompatibleBitmap(screen, client.right, client.bottom);
    ReleaseDC(dlg, screen);
    std::string problem;
    if (!draw || !whole || !part || !wholeImage || !partImage) {
        problem = "no device context to check the background behind the controls";
    } else {
        const HGDIOBJ oldWhole = SelectObject(whole, wholeImage), oldPart = SelectObject(part, partImage);
        SendMessageW(dlg, WM_ERASEBKGND, reinterpret_cast<WPARAM>(whole), 0);
        struct Walk {
            HWND dlg;
            HDC whole, part;
            ParentBackground draw;
            std::string* problem;
        } walk{dlg, whole, part, draw, &problem};
        EnumChildWindows(page, [](HWND child, LPARAM param) -> BOOL {
            auto& walk = *reinterpret_cast<Walk*>(param);
            wchar_t type[16]{};
            GetClassNameW(GetParent(child), type, ARRAYSIZE(type));
            RECT r{};
            GetClientRect(child, &r);
            if (!walk.problem->empty() || wcscmp(type, L"#32770") || !IsWindowVisible(child) || r.right < 4 || r.bottom < 4) return TRUE;
            POINT origin{};
            MapWindowPoints(child, walk.dlg, &origin, 1);
            walk.draw(child, walk.part, nullptr);
            for (const POINT at : {POINT{1, 1}, POINT{r.right - 2, 1}, POINT{r.right / 2, r.bottom / 2}, POINT{1, r.bottom - 2},
                                   POINT{r.right - 2, r.bottom - 2}})
                if (GetPixel(walk.part, at.x, at.y) != GetPixel(walk.whole, origin.x + at.x, origin.y + at.y)) {
                    *walk.problem = "the background behind control " + std::to_string(GetDlgCtrlID(child)) + " is not the window's";
                    break;
                }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&walk));
        SelectObject(whole, oldWhole);
        SelectObject(part, oldPart);
    }
    if (whole) DeleteDC(whole);
    if (part) DeleteDC(part);
    if (wholeImage) DeleteObject(wholeImage);
    if (partImage) DeleteObject(partImage);
    return problem;
}

// What the user sees after a resize: a control that kept the pixels painted for the old size shows as a patch of the wrong
// colors. Text, check boxes and sliders are transparent: their corners show the window background.
std::string StaleBehindControls(HWND dlg, HWND page) {
    RECT frame{}, client{};
    GetWindowRect(dlg, &frame);
    GetClientRect(dlg, &client);
    POINT inside{};
    ClientToScreen(dlg, &inside);
    inside.x -= frame.left;
    inside.y -= frame.top;
    HDC screen = GetDC(dlg);
    HDC shown = CreateCompatibleDC(screen), plain = CreateCompatibleDC(screen);
    HBITMAP shownImage = CreateCompatibleBitmap(screen, frame.right - frame.left, frame.bottom - frame.top);
    HBITMAP plainImage = CreateCompatibleBitmap(screen, client.right, client.bottom);
    ReleaseDC(dlg, screen);
    std::string problem;
    if (!shown || !plain || !shownImage || !plainImage) {
        problem = "no device context to check the pixels of the window";
    } else {
        const HGDIOBJ oldShown = SelectObject(shown, shownImage), oldPlain = SelectObject(plain, plainImage);
        RedrawWindow(dlg, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        SendMessageW(dlg, WM_ERASEBKGND, reinterpret_cast<WPARAM>(plain), 0);
        if (!PrintWindow(dlg, shown, PW_RENDERFULLCONTENT)) problem = "no picture of the window";
        struct Walk {
            HWND dlg;
            HDC shown, plain;
            POINT inside;
            std::string* problem;
        } walk{dlg, shown, plain, inside, &problem};
        if (problem.empty()) EnumChildWindows(page, [](HWND child, LPARAM param) -> BOOL {
            auto& walk = *reinterpret_cast<Walk*>(param);
            wchar_t type[24]{};
            GetClassNameW(child, type, ARRAYSIZE(type));
            const LONG style = GetWindowLongW(child, GWL_STYLE), staticKind = style & SS_TYPEMASK, buttonKind = style & BS_TYPEMASK;
            const bool text = !_wcsicmp(type, L"Static") && (staticKind <= SS_RIGHT || staticKind == SS_SIMPLE || staticKind == SS_LEFTNOWORDWRAP);
            const bool toggle = !_wcsicmp(type, L"Button") && !(style & BS_PUSHLIKE) &&
                                (buttonKind == BS_CHECKBOX || buttonKind == BS_AUTOCHECKBOX || buttonKind == BS_RADIOBUTTON ||
                                 buttonKind == BS_AUTORADIOBUTTON);
            RECT r{};
            GetClientRect(child, &r);
            if (!walk.problem->empty() || !IsWindowVisible(child) || r.right < 4 || r.bottom < 4 ||
                !(text || toggle || !_wcsicmp(type, TRACKBAR_CLASSW)))
                return TRUE;
            POINT origin{};
            MapWindowPoints(child, walk.dlg, &origin, 1);
            for (const POINT at : {POINT{0, 0}, POINT{r.right - 1, 0}, POINT{0, r.bottom - 1}, POINT{r.right - 1, r.bottom - 1}}) {
                const COLORREF seen = GetPixel(walk.shown, walk.inside.x + origin.x + at.x, walk.inside.y + origin.y + at.y);
                const COLORREF wanted = GetPixel(walk.plain, origin.x + at.x, origin.y + at.y);
                if (seen == CLR_INVALID || wanted == CLR_INVALID || std::abs(GetRValue(seen) - GetRValue(wanted)) > 2 ||
                    std::abs(GetGValue(seen) - GetGValue(wanted)) > 2 || std::abs(GetBValue(seen) - GetBValue(wanted)) > 2) {
                    char detail[160];
                    std::snprintf(detail, sizeof(detail), "%s %d shows #%06X instead of the window's #%06X at %ld,%ld", text ? "text" : toggle ? "check box" : "slider",
                                  GetDlgCtrlID(child), static_cast<unsigned>(seen) & 0xFFFFFF, static_cast<unsigned>(wanted) & 0xFFFFFF,
                                  origin.x + at.x, origin.y + at.y);
                    *walk.problem = detail;
                    break;
                }
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&walk));
        SelectObject(shown, oldShown);
        SelectObject(plain, oldPlain);
    }
    if (shown) DeleteDC(shown);
    if (plain) DeleteDC(plain);
    if (shownImage) DeleteObject(shownImage);
    if (plainImage) DeleteObject(plainImage);
    return problem;
}

// Shows every page in turn: alone, on the page host, with all its controls inside.
std::string EveryPageFits(HWND dlg) {
    for (const int id : kStudioPages) {
        if (std::string problem = PageGeometry(dlg); !problem.empty()) return problem; // pages not shown yet follow too
        SendMessageW(dlg, WM_COMMAND, id, 0);
        HWND page = GetDlgItem(dlg, id);
        if (!page || !IsWindowVisible(page)) return "page " + std::to_string(id) + " not shown";
        for (const int other : kStudioPages)
            if (other != id && GetDlgItem(dlg, other) && IsWindowVisible(GetDlgItem(dlg, other))) return "two pages shown";
        if (!ControlsInside(page)) return "a control of page " + std::to_string(id) + " leaves the page";
        if (std::string problem = BackdropBehindChildren(dlg, page); !problem.empty()) return problem + " (page " + std::to_string(id) + ")";
        if (std::string problem = StaleBehindControls(dlg, page); !problem.empty()) return problem + " (page " + std::to_string(id) + ")";
    }
    return PageGeometry(dlg);
}

// The studio is a resizable window: at any size, from its minimum (the template) to maximized, the header and the status
// line keep their places, every page takes the page host and the backdrop follows the client area.
bool FrameResizes(HWND dlg) {
    auto* state = pages::StateOf(dlg);
    if (!state) return Fail("studio state");
    RECT opening{};
    GetWindowRect(dlg, &opening);
    MINMAXINFO limits{};
    SendMessageW(dlg, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&limits));
    const SIZE least{limits.ptMinTrackSize.x, limits.ptMinTrackSize.y};
    const LONG_PTR style = GetWindowLongPtrW(dlg, GWL_STYLE);
    if (!(style & WS_THICKFRAME) || !(style & WS_MAXIMIZEBOX) || (GetWindowLongPtrW(dlg, GWL_EXSTYLE) & WS_EX_DLGMODALFRAME) ||
        std::abs((opening.right - opening.left) - least.cx) > 2 || std::abs((opening.bottom - opening.top) - least.cy) > 2)
        return Fail("resizable studio window whose minimum size is its opening size");
    const std::vector<LONG> edges = EdgeDistances(dlg);
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromWindow(dlg, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT work = monitor.rcWork;
    const auto percent = [&](int width, int height) {
        return SIZE{std::clamp<LONG>(MulDiv(least.cx, width, 100), least.cx, std::max<LONG>(least.cx, work.right - work.left)),
                    std::clamp<LONG>(MulDiv(least.cy, height, 100), least.cy, std::max<LONG>(least.cy, work.bottom - work.top))};
    };
    const auto verify = [&](const char* step) {
        PumpUntil([&] { return !state->backdropStale; }, 1500);
        RECT outer{}, client{};
        GetWindowRect(dlg, &outer);
        GetClientRect(dlg, &client);
        std::string problem = outer.right - outer.left < least.cx - 2 || outer.bottom - outer.top < least.cy - 2
                                  ? std::string("window below its minimum size") : FrameProblem(dlg, edges);
        if (problem.empty()) problem = EveryPageFits(dlg);
        if (problem.empty() && !ContinuousBackdrop(dlg, GetDlgItem(dlg, state->page))) problem = "backdrop not continuous over the client area";
        if (problem.empty()) return true;
        return Fail((problem + " [" + step + ", client " + std::to_string(client.right) + "x" + std::to_string(client.bottom) + "]").c_str());
    };
    const auto place = [&](const char* step, SIZE size) {
        SetWindowPos(dlg, nullptr, work.left, work.top, size.cx, size.cy, SWP_NOZORDER | SWP_NOACTIVATE);
        return verify(step);
    };
    if (!place("wider", percent(150, 100)) || !place("taller", percent(100, 140)) || !place("larger", percent(150, 140)) ||
        !place("minimum", percent(100, 100)) || !place("below the minimum", {least.cx - 120, least.cy - 90}))
        return false;
    for (int i = 0; i <= 12; ++i) { // a drag: a size every few milliseconds, the backdrop catches up when it ends
        const SIZE size = percent(100 + 4 * i, 100 + 3 * i);
        SetWindowPos(dlg, nullptr, work.left, work.top, size.cx, size.cy, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    SendMessageW(dlg, WM_EXITSIZEMOVE, 0, 0);
    if (state->backdropStale) return Fail("backdrop rebuilt when the drag ends");
    if (!verify("end of a drag")) return false;
    ShowWindow(dlg, SW_MAXIMIZE);
    if (!IsZoomed(dlg)) return Fail("maximizing the studio window");
    if (!verify("maximized")) return false;
    RECT zoomed{};
    GetWindowRect(dlg, &zoomed);
    ShowWindow(dlg, SW_RESTORE);
    SetWindowPos(dlg, nullptr, opening.left, opening.top, opening.right - opening.left, opening.bottom - opening.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    if (IsZoomed(dlg)) return Fail("restoring the studio window");
    if (!verify("opening size")) return false;
    std::printf("Studio frame: %ld x %ld px at the minimum, %ld x %ld px maximized; %zu pages on the page host at every size.\n",
                least.cx, least.cy, zoomed.right - zoomed.left, zoomed.bottom - zoomed.top, std::size(kStudioPages));
    SendMessageW(dlg, WM_COMMAND, IDD_MIXER, 0); // the page the next steps expect
    return true;
}

// Stands for the tray window that owns the studio in the application: records the requests to turn Maximus on, the times
// the studio went to the tray and the language choices Settings sent.
struct FakeTray {
    int requests = 0;
    WPARAM kind = ~WPARAM{};
    LPARAM argument = 1;
    LRESULT answer = 1;
    int hidden = 0, hints = 0;
    int languages = 0;
    WPARAM language = ~WPARAM{};
} fakeTray;

LRESULT CALLBACK FakeTrayProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_APP_STUDIO_HIDDEN) {
        ++fakeTray.hidden;
        fakeTray.hints += wParam != 0;
        return 0;
    }
    if (message == WM_APP_LANGUAGE) {
        ++fakeTray.languages;
        fakeTray.language = wParam;
        return 0;
    }
    if (message != WM_APP_SPATIAL_SELECT) return DefWindowProcW(window, message, wParam, lParam);
    ++fakeTray.requests;
    fakeTray.kind = wParam;
    fakeTray.argument = lParam;
    return fakeTray.answer;
}

// Makes the tray the owner of the studio for its lifetime, then gives the owner back.
class TrayOwner {
public:
    explicit TrayOwner(HWND dlg) : dialog_(dlg), previous_(GetWindow(dlg, GW_OWNER)) {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSW trayClass{};
        trayClass.lpfnWndProc = FakeTrayProc;
        trayClass.hInstance = instance;
        trayClass.lpszClassName = kWindowClass;
        registered_ = RegisterClassW(&trayClass) != 0;
        if (registered_) tray_ = CreateWindowExW(0, kWindowClass, nullptr, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
        if (tray_) SetWindowLongPtrW(dialog_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(tray_));
    }
    ~TrayOwner() {
        SetWindowLongPtrW(dialog_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(previous_));
        if (tray_) DestroyWindow(tray_);
        if (registered_) UnregisterClassW(kWindowClass, GetModuleHandleW(nullptr));
    }
    TrayOwner(const TrayOwner&) = delete;
    TrayOwner& operator=(const TrayOwner&) = delete;
    explicit operator bool() const { return tray_ != nullptr; }

private:
    HWND dialog_, previous_, tray_ = nullptr;
    bool registered_ = false;
};

bool PowerLogic() {
    const pages::PowerView none = pages::PowerViewFor(false, true), idle = pages::PowerViewFor(true, false),
                           on = pages::PowerViewFor(true, true);
    if (none.enabled || none.checked || wcscmp(none.text, Tr(L"Maximus off")) || !idle.enabled || idle.checked ||
        wcscmp(idle.text, Tr(L"Maximus off")) || !on.enabled || !on.checked || wcscmp(on.text, Tr(L"Maximus on")))
        return Fail("label and state of the Maximus button");
    Endpoint output;
    output.guid = L"{ffffffff-0000-4000-8000-0000000000bb}";
    Settings settings;
    if (pages::MaximusOnFor(output, settings)) return Fail("Maximus on for an output without processing");
    output.pack.state = PackState::NotSelected;
    if (pages::MaximusOnFor(output, settings)) return Fail("Maximus on while the effects pack is not chosen");
    output.pack.state = PackState::Selected;
    if (!pages::MaximusOnFor(output, settings)) return Fail("Maximus on with the pack selected");
    output.sysFxDisabled = true;
    if (pages::MaximusOnFor(output, settings)) return Fail("Maximus on while audio enhancements are off");
    output.sysFxDisabled = false;
    settings.disabledEndpoints.push_back(output.guid);
    if (pages::MaximusOnFor(output, settings)) return Fail("Maximus on for an output that is switched off");
    settings.disabledEndpoints.clear();
    output.guid.clear();
    if (pages::MaximusOnFor(output, settings)) return Fail("Maximus on without an output");
    return true;
}

// The header button turns Maximus on or off for the default output; the tray applies the whole setup when it owns the studio.
bool PowerButton(HWND dlg) {
    if (!PowerLogic()) return false;
    auto* state = pages::StateOf(dlg);
    HWND power = GetDlgItem(dlg, IDC_POWER);
    const RECT button = RectIn(dlg, power), gear = RectIn(dlg, GetDlgItem(dlg, IDC_SETTINGS));
    const LONG_PTR style = GetWindowLongPtrW(power, GWL_STYLE);
    HIGHCONTRASTW contrast{sizeof(contrast)};
    BUTTON_IMAGELIST glyph{};
    if (!state || !state->powerTip || !IsWindowVisible(power) || (style & BS_TYPEMASK) != BS_AUTOCHECKBOX || !(style & BS_PUSHLIKE) ||
        button.right > gear.left || gear.left - button.right > MulDiv(12, GetDpiForWindow(dlg), 96) || button.top != gear.top ||
        button.bottom != gear.bottom || !SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) ||
        (!(contrast.dwFlags & HCF_HIGHCONTRASTON) && (!Button_GetImageList(power, &glyph) || !glyph.himl || glyph.himl == BCCL_NOGLYPH)))
        return Fail("push button with a power glyph, immediately left of Settings");
    const auto real = [] {
        const auto outputs = EnumerateEndpoints();
        const Endpoint* output = FindDefaultEndpoint(outputs);
        Settings settings;
        return pages::PowerViewFor(output != nullptr, output && ReadSettings(settings) == ERROR_SUCCESS && pages::MaximusOnFor(*output, settings));
    };
    const auto shows = [&](const pages::PowerView& view) {
        return (IsWindowEnabled(power) != FALSE) == view.enabled && (IsDlgButtonChecked(dlg, IDC_POWER) == BST_CHECKED) == view.checked &&
               ItemText(dlg, IDC_POWER) == view.text;
    };
    SendMessageW(dlg, WM_ACTIVATE, WA_ACTIVE, 0);
    if (!shows(real())) return Fail("button state read from the default output when the window is activated");

    Endpoint probe;
    probe.guid = L"{ffffffff-0000-4000-8000-0000000000bb}";
    probe.name = L"Test output";
    probe.maximusInstalled = true; // processing attached: the button can be on
    const auto stored = [&] {
        Settings settings;
        return ReadSettings(settings) == ERROR_SUCCESS && IsMaximusEnabled(settings, probe.guid);
    };
    // A page change reads the settings again for the output the frame already knows; any refresh looks for the output again.
    const auto show = [&](const Endpoint& output) {
        state->defaultOutput = output;
        SendMessageW(dlg, WM_COMMAND, IDD_SOUND, 0);
    };
    const auto press = [&] { SendMessageW(power, BM_CLICK, 0, 0); };
    const auto command = [&] { SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDC_POWER, BN_CLICKED), reinterpret_cast<LPARAM>(power)); };

    show({});
    if (!shows(pages::PowerViewFor(false, true))) return Fail("button off and disabled without a default output");
    if (SetMaximusEnabled(probe.guid, true) != ERROR_SUCCESS) return Fail("enabling the test output");
    show(probe);
    wchar_t help[256]{};
    TTTOOLINFOW tip{sizeof(tip)};
    tip.uFlags = TTF_IDISHWND;
    tip.hwnd = dlg;
    tip.uId = reinterpret_cast<UINT_PTR>(power);
    tip.lpszText = help;
    SendMessageW(state->powerTip, TTM_GETTEXTW, ARRAYSIZE(help), reinterpret_cast<LPARAM>(&tip));
    if (!shows(pages::PowerViewFor(true, true)) || !wcsstr(help, probe.name.c_str()))
        return Fail("button on, with a tooltip naming the default output");
    press();
    if (stored() || state->spatialBusy) return Fail("turning Maximus off writes the setting");
    show(probe);
    if (!shows(pages::PowerViewFor(true, false))) return Fail("button off once the output is switched off");
    {
        fakeTray = {};
        const TrayOwner tray(dlg);
        if (!tray) return Fail("tray window standing for the owner");
        press();
        if (fakeTray.requests != 1 || fakeTray.kind != static_cast<WPARAM>(SelectionKind::Maximus) || fakeTray.argument != 0 ||
            stored() || !state->spatialBusy || IsWindowEnabled(power))
            return Fail("turning Maximus on is requested from the tray, which does the work");
        command();
        if (fakeTray.requests != 1) return Fail("second request while the first is pending");
        SendMessageW(dlg, WM_APP_REFRESH, 0, 0);
        if (state->spatialBusy || !shows(real())) return Fail("button refreshed when the tray reports completion");
        show(probe);
        fakeTray.answer = 0; // done synchronously: the studio refreshes itself
        press();
        if (fakeTray.requests != 2 || state->spatialBusy || !shows(real())) return Fail("tray answering synchronously");
    }
    show(probe);
    press(); // no tray: the setting is written here
    if (!stored() || state->spatialBusy) return Fail("turning Maximus on without the tray writes the setting");
    SendMessageW(dlg, pages::WM_APP_POWER_CHANGED, 0, 0);
    if (!shows(real())) return Fail("button follows a change made outside the header");
    if (SetMaximusEnabled(probe.guid, true) != ERROR_SUCCESS || !DefaultFollowsLive()) return Fail("default profile follows the Maximus button");
    SendMessageW(dlg, WM_COMMAND, IDD_SOUND, 0);
    std::printf("Maximus button: state of the default output, tooltip, tray request, local fallback and refresh verified.\n");
    return true;
}

// Closing the studio the tray owns (X, Alt+F4, Esc) only hides it and stops the visualizer's clock; the tray alone ends it.
bool HidesToTray(HWND dlg) {
    fakeTray = {};
    const TrayOwner tray(dlg);
    if (!tray) return Fail("tray window standing for the owner");
    const auto drawing = [] { return VisualizerStatistics().clockRunning; };
    const auto idle = [] {
        const VisualizerStats stats = VisualizerStatistics();
        return !stats.clockRunning && !stats.watching && !stats.active;
    };
    const auto hiddenTimes = [](int times) { return PumpUntil([times] { return fakeTray.hidden == times; }, 2000) && fakeTray.hints == 1; };
    SendMessageW(dlg, WM_COMMAND, IDD_VISUALIZER, 0);
    if (!PumpUntil(drawing, 3000)) return Fail("visualizer drawing while its page is shown");
    SendMessageW(dlg, WM_CLOSE, 0, 0);
    if (!IsWindow(dlg) || IsWindowVisible(dlg) || !hiddenTimes(1)) return Fail("closing the studio hides it in the tray and says so once");
    if (!PumpUntil(idle, 3000)) return Fail("no frame and no watching while the studio is in the tray");
    RevealStudio(dlg);
    if (!IsWindowVisible(dlg) || IsIconic(dlg) || !PumpUntil(drawing, 3000)) return Fail("studio shown again from the tray");
    ShowWindow(dlg, SW_MINIMIZE);
    if (!IsIconic(dlg) || !PumpUntil([] { return VisualizerStatistics().watching; }, 3000)) return Fail("minimized studio watched, not drawn");
    RevealStudio(dlg);
    if (IsIconic(dlg) || !IsWindowVisible(dlg) || !PumpUntil(drawing, 3000)) return Fail("minimized studio restored from the tray");
    SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
    if (!IsWindow(dlg) || IsWindowVisible(dlg) || !hiddenTimes(2)) return Fail("Escape hides the studio too, without a second notice");
    RevealStudio(dlg);
    SendMessageW(dlg, WM_COMMAND, IDD_SOUND, 0);
    std::puts("Tray: the closed studio stays alive, stops drawing and comes back from the tray or the taskbar.");
    return true;
}

// A studio the tray owns never closes by itself, so the language OK saved must reach the tray, which rebuilds the studio.
// Cancel, OK with the same language and a studio without the tray send nothing; only the latter shows the notice.
bool SettingsLanguageToTray(HWND dlg) {
    const DWORD english = LanguageChoiceOf(L"en"), french = LanguageChoiceOf(L"fr"), original = CurrentLanguageChoice();
    const DWORD other = original == english ? french : english;
    if (!other) return Fail("the French catalog is not embedded");
    pages::PlaybackPreferences prefs;
    if (pages::ReadPlaybackPreferences(prefs) != ERROR_SUCCESS) return Fail("reading the playback preferences");
    expectedPlayerOptions = prefs.sidecarSubtitles; // every open toggles both options, OK saves them
    const std::wstring notice = Tr(L"The language will change the next time you open the studio.");
    const auto open = [&](DWORD choice, WPARAM button) {
        expectedSettingsLanguage = CurrentLanguageChoice();
        chosenSettingsLanguage = choice;
        settingsOpacity = 100;
        settingsButton = button;
        settingsLive = false;
        SetDlgItemTextW(dlg, IDC_STATUS, L"");
        const UINT_PTR timer = SetTimer(nullptr, 0, 50, DriveSettings);
        SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDC_SETTINGS, BN_CLICKED), reinterpret_cast<LPARAM>(GetDlgItem(dlg, IDC_SETTINGS)));
        KillTimer(nullptr, timer);
        if (button == IDOK) expectedPlayerOptions = !expectedPlayerOptions;
        return settingsLive;
    };
    fakeTray = {};
    {
        const TrayOwner tray(dlg);
        if (!tray) return Fail("tray window standing for the owner");
        if (!open(other, IDCANCEL) || CurrentLanguageChoice() != original || PumpUntil([] { return fakeTray.languages != 0; }, 300))
            return Fail("Settings canceled: the language stays and the tray is not told");
        if (!open(original, IDOK) || PumpUntil([] { return fakeTray.languages != 0; }, 300))
            return Fail("Settings saved with the same language: the tray is not told");
        if (!open(other, IDOK) || CurrentLanguageChoice() != other || !PumpUntil([] { return fakeTray.languages == 1; }, 2000) ||
            fakeTray.language != other || ItemText(dlg, IDC_STATUS) == notice)
            return Fail("Settings saved with another language: the tray is told once and no notice announces a later change");
    }
    if (!open(original, IDOK) || CurrentLanguageChoice() != original || fakeTray.languages != 1 || ItemText(dlg, IDC_STATUS) != notice)
        return Fail("without the tray, Settings announces that the language changes the next time the studio opens");
    std::puts("Settings: a saved language reaches the tray that owns the studio; without the tray the notice stays.");
    return true;
}

bool onlinePicker = false;
void CALLBACK DriveHeadphones(HWND, UINT, UINT_PTR timer, DWORD) {
    HWND picker{};
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM data) -> BOOL {
        if (GetWindow(window, GW_OWNER) != active || !GetDlgItem(window, IDC_HP_MODELS)) return TRUE;
        *reinterpret_cast<HWND*>(data) = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&picker));
    const HWND list = GetDlgItem(picker, IDC_HP_MODELS);
    if (!list) return;
    KillTimer(nullptr, timer);
    if (onlinePicker) {
        const bool prefilled = ItemText(picker, IDC_HP_SEARCH) == L"Model 123";
        SendDlgItemMessageW(picker, IDC_HP_ONLINE, BM_CLICK, 0, 0);
        const bool selected = SendMessageW(list, LB_GETCOUNT, 0, 0) == 1 && ItemText(picker, IDC_HP_SOURCE).find(L"TestLab") != std::wstring::npos;
        if (!prefilled || !selected)
            std::fprintf(stderr, "Online picker: query=%ls status=%ls source=%ls\n", ItemText(picker, IDC_HP_SEARCH).c_str(),
                         ItemText(picker, IDC_HP_COUNT).c_str(), ItemText(picker, IDC_HP_SOURCE).c_str());
        SendMessageW(picker, WM_COMMAND, prefilled && selected ? IDOK : IDCANCEL, 0);
        if (IsWindowVisible(picker)) PostMessageW(picker, WM_COMMAND, IDCANCEL, 0);
        return;
    }
    SetDlgItemTextW(picker, IDC_HP_SEARCH, L"");
    const auto total = SendMessageW(list, LB_GETCOUNT, 0, 0);
    bool brands = true;
    for (const auto& [query, model] : {std::pair{L"sony wh1000xm5", L"Sony WH-1000XM5"},
                                      std::pair{L"skull candy crusher", L"Skullcandy Crusher Evo"},
                                      std::pair{L"pro beats studio", L"Beats Studio Pro"}}) {
        SetDlgItemTextW(picker, IDC_HP_SEARCH, query);
        if (SendMessageW(list, LB_FINDSTRINGEXACT, -1, reinterpret_cast<LPARAM>(model)) == LB_ERR) brands = false;
    }
    SetDlgItemTextW(picker, IDC_HP_SEARCH, L"no such headphone 9999");
    const auto empty = SendMessageW(list, LB_GETCOUNT, 0, 0);
    const bool loadDisabled = !IsWindowEnabled(GetDlgItem(picker, IDOK));
    SetDlgItemTextW(picker, IDC_HP_SEARCH, L"HD650 sEnHeIsEr");
    const auto row = SendMessageW(list, LB_FINDSTRINGEXACT, -1, reinterpret_cast<LPARAM>(L"Sennheiser HD 650"));
    const auto matches = SendMessageW(list, LB_GETCOUNT, 0, 0);
    bool ok = brands && total >= 9183 && !empty && loadDisabled && row != LB_ERR && matches < 100;
    if (ok) {
        SendMessageW(list, LB_SETCURSEL, row, 0);
        SendMessageW(picker, WM_COMMAND, MAKEWPARAM(IDC_HP_MODELS, LBN_SELCHANGE), reinterpret_cast<LPARAM>(list));
        ok = IsWindowEnabled(GetDlgItem(picker, IDOK)) && ItemText(picker, IDC_HP_SOURCE).find(L"oratory1990") != std::wstring::npos;
    }
    if (!ok) std::fprintf(stderr, "Headphone picker: total=%lld empty=%lld disabled=%d matches=%lld row=%lld source=%ls\n",
                          total, empty, loadDisabled, matches, row, ItemText(picker, IDC_HP_SOURCE).c_str());
    SendMessageW(picker, WM_COMMAND, ok ? IDOK : IDCANCEL, 0);
}

void CALLBACK RecallMeasuredDevice(HWND, UINT, UINT_PTR timer, DWORD) {
    HWND dialog{};
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM data) -> BOOL {
        if (GetWindow(window, GW_OWNER) != active || !GetDlgItem(window, IDC_MD_SAVED)) return TRUE;
        *reinterpret_cast<HWND*>(data) = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&dialog));
    if (!dialog) return;
    KillTimer(nullptr, timer);
    if (IsWindowEnabled(GetDlgItem(dialog, IDC_MD_USE_CURVE))) {
        SetDlgItemTextW(dialog, IDC_MD_NAME, L"Monitor copy");
        SendDlgItemMessageW(dialog, IDC_MD_USE_CURVE, BM_CLICK, 0, 0);
        SendMessageW(dialog, WM_COMMAND, IsWindowEnabled(GetDlgItem(dialog, IDOK)) ? IDOK : IDCANCEL, 0);
        return;
    }
    const auto i = SendDlgItemMessageW(dialog, IDC_MD_SAVED, CB_FINDSTRINGEXACT, -1, reinterpret_cast<LPARAM>(L"Measured monitor"));
    if (i != CB_ERR && !IsWindowEnabled(GetDlgItem(dialog, IDOK))) {
        SendDlgItemMessageW(dialog, IDC_MD_SAVED, CB_SETCURSEL, i, 0);
        SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(IDC_MD_SAVED, CBN_SELCHANGE), 0);
        if (IsWindowEnabled(GetDlgItem(dialog, IDOK)) && ItemText(dialog, IDC_MD_STATUS).find(L"32000") != std::wstring::npos) {
            SendMessageW(dialog, WM_COMMAND, IDOK, 0);
            return;
        }
    }
    SendMessageW(dialog, WM_COMMAND, IDCANCEL, 0);
}

int expectedAudioTest{};
bool openedAudioTest{};
void CALLBACK CheckAudioTest(HWND, UINT, UINT_PTR timer, DWORD) {
    HWND dialog{};
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM data) -> BOOL {
        if (GetWindow(window, GW_OWNER) != active || !IsWindowVisible(window) || GetClassLongPtrW(window, GCW_ATOM) != 32770) return TRUE;
        *reinterpret_cast<HWND*>(data) = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&dialog));
    if (!dialog) return;
    KillTimer(nullptr, timer);
    const bool response = expectedAudioTest == IDC_AEQ_TEST_RESPONSE;
    const bool output = expectedAudioTest != IDC_AEQ_TEST_MIC;
    const bool mic = expectedAudioTest != IDC_AEQ_TEST_OUTPUT;
    const auto selected = [&](int id) { return SendDlgItemMessageW(dialog, id, CB_GETCURSEL, 0, 0) >= 0; };
    openedAudioTest = GetDlgItem(dialog, IDC_MD_HINT) && GetDlgItem(dialog, IDC_MD_SAMPLE) &&
        !!IsWindowEnabled(GetDlgItem(dialog, IDC_MD_OUTPUT)) == output &&
        !!IsWindowEnabled(GetDlgItem(dialog, IDC_MD_MIC)) == mic &&
        !!IsWindowEnabled(GetDlgItem(dialog, IDC_MD_SAMPLE)) == ((!output || selected(IDC_MD_OUTPUT)) && (!mic || selected(IDC_MD_MIC))) &&
        !IsWindowEnabled(GetDlgItem(dialog, IDOK)) && !!IsWindowVisible(GetDlgItem(dialog, IDOK)) == response;
    SendMessageW(dialog, WM_COMMAND, IDCANCEL, 0);
}

bool Exercise(HWND dlg) {
    const AudioResolution current{48000, 16, 2, false};
    bool downgrade = false;
    const auto quality = RankFormats(current, [&](DWORD hz, WORD bits, WORD container) -> HRESULT {
        if (hz < current.hz || bits < current.bits) downgrade = true;
        if ((hz == 96000 && bits == 24 && container == 32) || (hz == 192000 && bits == 16)) return S_OK;
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    });
    if (downgrade || quality.probe != S_OK || !quality.higher() || quality.best.bits != 24 || quality.best.hz != 96000 ||
        RankFormats(current, [](DWORD, WORD, WORD) { return E_ACCESSDENIED; }).probe != E_ACCESSDENIED)
        return Fail("PCM format ranking and probe error");
    HWND sound = GetDlgItem(dlg, IDD_SOUND);
    HWND spatial = GetDlgItem(dlg, IDD_SPATIAL);
    HWND effects = GetDlgItem(dlg, IDD_EFFECTS);
    const HWND mixer = GetDlgItem(dlg, IDD_MIXER);
    const auto click = [&](int id) { SendMessageW(GetDlgItem(sound, id), BM_CLICK, 0, 0); };
    const auto flush = [&] { SendMessageW(dlg, WM_COMMAND, IDOK, 0); }; // Enter: save without waiting for the delay
    const auto notify = [&](HWND page, int id, int code) {
        SendMessageW(page, WM_COMMAND, MAKEWPARAM(id, code), reinterpret_cast<LPARAM>(GetDlgItem(page, id)));
    };
    if (IsWindowEnabled(GetWindow(dlg, GW_OWNER))) return Fail("owner not disabled");
    HWND player = GetDlgItem(dlg, IDD_PLAYER);
    if (!IsWindowVisible(player) || TabCtrl_GetCurSel(GetDlgItem(dlg, IDC_SECTION)) != 0) return Fail("the Player is the first page");
    TCITEMW firstTab{};
    wchar_t firstLabel[32]{};
    firstTab.mask = TCIF_TEXT;
    firstTab.pszText = firstLabel;
    firstTab.cchTextMax = ARRAYSIZE(firstLabel);
    if (!TabCtrl_GetItem(GetDlgItem(dlg, IDC_SECTION), 0, &firstTab) || wcscmp(firstLabel, Tr(L"Player")))
        return Fail("the Player is the first tab");
    if (IsWindowVisible(sound) || IsWindowVisible(effects) || IsWindowVisible(spatial)) return Fail("two pages visible");
    SendMessageW(dlg, WM_COMMAND, IDD_SOUND, 0);
    if (!IsWindowVisible(sound) || IsWindowVisible(player)) return Fail("Equalizer page selected from the Player");
    HWND autoEq = GetDlgItem(sound, IDD_AUTOEQ);
    if (!autoEq || IsWindowVisible(autoEq) || !IsWindowVisible(GetDlgItem(sound, IDC_EQ_GRAPH)))
        return Fail("graphic EQ is the initial Equalizer view");
    click(IDC_EQ_AUTO_VIEW);
    if (!IsWindowVisible(GetDlgItem(autoEq, IDC_AEQ_PLOT)) || IsWindowVisible(GetDlgItem(sound, IDC_EQ_GRAPH)) ||
        TabCtrl_GetCurSel(GetDlgItem(dlg, IDC_SECTION)) != 1 || IsWindowEnabled(GetDlgItem(autoEq, IDC_AEQ_OPTIMIZE)) ||
        IsDlgButtonChecked(autoEq, IDC_AEQ_ENABLE) != BST_CHECKED ||
        SendDlgItemMessageW(autoEq, IDC_AEQ_FILTERLIST, LB_GETCOUNT, 0, 0) != 1)
        return Fail("Auto EQ opens inside Equalizer with the saved correction");
    for (int id : {IDC_AEQ_TEST_OUTPUT, IDC_AEQ_TEST_MIC, IDC_AEQ_TEST_RESPONSE}) {
        expectedAudioTest = id;
        openedAudioTest = false;
        const auto timer = SetTimer(nullptr, 0, 50, CheckAudioTest);
        if (!timer) return Fail("opening audio test from the Equalizer");
        SendDlgItemMessageW(autoEq, id, BM_CLICK, 0, 0);
        KillTimer(nullptr, timer);
        if (!openedAudioTest || IsWindowEnabled(GetDlgItem(autoEq, IDC_AEQ_OPTIMIZE)) ||
            SendDlgItemMessageW(autoEq, IDC_AEQ_FILTERLIST, LB_GETCOUNT, 0, 0) != 1)
            return Fail("each primary Auto EQ action opens its own test; cancelling preserves the draft");
    }
    SendDlgItemMessageW(autoEq, IDC_AEQ_ENABLE, BM_CLICK, 0, 0);
    click(IDC_EQ_MANUAL_VIEW);
    SendMessageW(dlg, WM_COMMAND, IDD_AUTOEQ, 0);
    MaximusParametricEq savedEq{};
    if (!IsWindowVisible(autoEq) || IsDlgButtonChecked(autoEq, IDC_AEQ_ENABLE) != BST_UNCHECKED ||
        ReadParametricEq(savedEq) != ERROR_SUCCESS || !savedEq.enabled)
        return Fail("switching EQ views retains but does not apply an edit");
    SendDlgItemMessageW(autoEq, IDC_AEQ_APPLY, BM_CLICK, 0, 0);
    if (ReadParametricEq(savedEq) != ERROR_SUCCESS || savedEq.enabled || savedEq.count != 1 || savedEq.filter[0].hz != 1000)
        return Fail("Apply in the embedded Auto EQ view bypasses the saved filter without discarding it");
    {
        auto& output = pages::StateOf(dlg)->defaultOutput.name;
        const auto original = output;
        output = L"Headphones (Model 123 Stereo)";
        const auto timer = SetTimer(nullptr, 0, 50, DriveHeadphones);
        if (!timer) return Fail("online picker timer");
        net::SetTransport([](const net::HttpRequest& request, net::HttpResult& result) -> HRESULT {
            result.status = 200;
            if (request.url.ends_with(L"/INDEX.md"))
                result.body = "- [Model 123](./TestLab/test/Model%20123) by TestLab\n- [Other](./lab/test/Other) by lab\n";
            else if (request.url.ends_with(L"/Model%20123%20ParametricEQ.txt"))
                result.body = "Preamp: -1 dB\nFilter 1: ON PK Fc 120 Hz Gain 1 dB Q 1.0\n";
            else return E_INVALIDARG;
            return S_OK;
        });
        onlinePicker = true;
        SendDlgItemMessageW(autoEq, IDC_AEQ_HEADPHONES, BM_CLICK, 0, 0);
        onlinePicker = false;
        KillTimer(nullptr, timer);
        net::SetTransport(nullptr);
        output = original;
        if (ItemText(autoEq, IDC_AEQ_STATUS).find(L"Model 123") == std::wstring::npos ||
            ReadParametricEq(savedEq) != ERROR_SUCCESS || savedEq.enabled || savedEq.filter[0].hz != 1000)
            return Fail("online picker prefilled from output, selected and imported without applying");
    }
    const UINT_PTR pickerTimer = SetTimer(nullptr, 0, 50, DriveHeadphones);
    if (!pickerTimer) return Fail("opening headphone picker test");
    SendDlgItemMessageW(autoEq, IDC_AEQ_HEADPHONES, BM_CLICK, 0, 0);
    KillTimer(nullptr, pickerTimer);
    const auto draftFilters = SendDlgItemMessageW(autoEq, IDC_AEQ_FILTERLIST, LB_GETCOUNT, 0, 0);
    const auto draftStatus = ItemText(autoEq, IDC_AEQ_STATUS);
    if (draftFilters != 10 || draftStatus.find(L"Sennheiser HD 650") == std::wstring::npos ||
        ReadParametricEq(savedEq) != ERROR_SUCCESS || savedEq.enabled || savedEq.count != 1) {
        std::fprintf(stderr, "Headphone draft: button=%p filters=%lld status=%ls\n", GetDlgItem(autoEq, IDC_AEQ_HEADPHONES), draftFilters, draftStatus.c_str());
        return Fail("searching the offline device catalog and loading the selected preset without applying it");
    }
    SendDlgItemMessageW(autoEq, IDC_AEQ_APPLY, BM_CLICK, 0, 0);
    if (ReadParametricEq(savedEq) != ERROR_SUCCESS || !savedEq.enabled || savedEq.count != 10 || savedEq.preamp_tenths != -61 ||
        savedEq.filter[0].type != MAXIMUS_PEQ_LOW_SHELF || savedEq.filter[0].hz != 105 || savedEq.filter[0].gain_tenths != 64)
        return Fail("applying the published HD 650 preamp and filters");
    const auto harman = SendDlgItemMessageW(autoEq, IDC_AEQ_TARGET, CB_FINDSTRINGEXACT, -1, reinterpret_cast<LPARAM>(L"Harman over-ear 2018"));
    if (harman == CB_ERR) return Fail("Harman target missing from Auto EQ");
    SendDlgItemMessageW(autoEq, IDC_AEQ_TARGET, CB_SETCURSEL, harman, 0);
    notify(autoEq, IDC_AEQ_TARGET, CBN_SELCHANGE);
    if (ItemText(autoEq, IDC_AEQ_STATUS) != TrFormat(L"Target curve loaded: %u points.", 695u))
        return Fail("selecting the bundled Harman curve loads its published frequency points");
    measurement::Device monitor{32000, {{80, 125, 250, 500, 1000, 2000, 4000, 8000}, {-3, -2, -1, 0, 1, 0, -2, -4}}};
    if (measurement::CreateDevice(L"Measured monitor", monitor)) return Fail("seeding a personal measurement in the private hive");
    const auto editDevice = [&] {
        const auto timer = SetTimer(nullptr, 0, 50, RecallMeasuredDevice);
        if (!timer) return false;
        SendDlgItemMessageW(autoEq, IDC_AEQ_DEVICES, BM_CLICK, 0, 0);
        KillTimer(nullptr, timer);
        return true;
    };
    if (!editDevice() || !IsWindowEnabled(GetDlgItem(autoEq, IDC_AEQ_OPTIMIZE)) || IsWindowEnabled(GetDlgItem(autoEq, IDC_AEQ_APPLY)) ||
        ItemText(autoEq, IDC_AEQ_STATUS).find(L"32000") == std::wstring::npos ||
        ReadParametricEq(savedEq) || savedEq.count != 10 || savedEq.preamp_tenths != -61)
        return Fail("offline recall sets the design rate, discards stale filters and preserves the active EQ");
    measurement::Device copy;
    if (!editDevice() || measurement::ReadDevice(L"Monitor copy", copy) || copy.rate != monitor.rate ||
        copy.response.db != monitor.response.db || copy.response.hz != monitor.response.hz ||
        ItemText(autoEq, IDC_AEQ_STATUS).find(L"Monitor copy") == std::wstring::npos)
        return Fail("creating a new named device from the loaded measurement without opening audio streams");
    // The recalled measurement optimized on the Harman curve with the high-pass + peaking model and 5 filters: the status
    // gives both deviations, a high-pass comes first and shows no gain. The file target without a file asks for one.
    const auto choose = [&](int id, LRESULT index) {
        SendDlgItemMessageW(autoEq, id, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        notify(autoEq, id, CBN_SELCHANGE);
    };
    const auto filterRow = [&](int index) {
        wchar_t text[128]{};
        SendDlgItemMessageW(autoEq, IDC_AEQ_FILTERLIST, LB_GETTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text));
        return std::wstring(text);
    };
    choose(IDC_AEQ_MODEL, 1);
    choose(IDC_AEQ_FILTERS, 2);
    SendDlgItemMessageW(autoEq, IDC_AEQ_OPTIMIZE, BM_CLICK, 0, 0);
    const bool fitted = PumpUntil([&] { return ItemText(autoEq, IDC_AEQ_STATUS).starts_with(L"Optimized: deviation "); }, 30000);
    const int fittedRows = static_cast<int>(SendDlgItemMessageW(autoEq, IDC_AEQ_FILTERLIST, LB_GETCOUNT, 0, 0));
    bool shaped = fittedRows >= 1 && fittedRows <= 5;
    for (int i = 0; shaped && i < fittedRows; ++i) {
        const std::wstring text = filterRow(i);
        shaped = text.starts_with(L"HP  ") ? i == 0 && !text.ends_with(L" dB") : text.starts_with(L"PK  ") && text.ends_with(L" dB");
    }
    if (!fitted || !shaped || !IsWindowEnabled(GetDlgItem(autoEq, IDC_AEQ_APPLY))) {
        std::fprintf(stderr, "Auto EQ optimize: status \"%ls\", %d rows, first \"%ls\".\n", ItemText(autoEq, IDC_AEQ_STATUS).c_str(), fittedRows,
                     fittedRows > 0 ? filterRow(0).c_str() : L"");
        return Fail("optimizing a recalled measurement: deviations in the status, high-pass first without gain, peaking rows with gain");
    }
    choose(IDC_AEQ_TARGET, 2);
    SendDlgItemMessageW(autoEq, IDC_AEQ_OPTIMIZE, BM_CLICK, 0, 0);
    if (ItemText(autoEq, IDC_AEQ_STATUS) != Tr(L"Load a target curve before optimizing.") || !IsWindowEnabled(GetDlgItem(autoEq, IDC_AEQ_OPTIMIZE)))
        return Fail("the file target without a file asks for one instead of optimizing");
    choose(IDC_AEQ_TARGET, harman);
    if (catalogUiOnly) return true;
    click(IDC_EQ_MANUAL_VIEW);
    SendMessageW(dlg, WM_COMMAND, IDD_SPATIAL, 0);
    const auto endpoints = EnumerateEndpoints();
    const Endpoint* output = FindDefaultEndpoint(endpoints);
    if (!output || (!output->hasMaximusPath() && output->pack.state != PackState::NotSelected)) {
        const std::wstring status = ItemText(spatial, IDC_SPATIAL_STATUS);
        if (output ? status.find(SpatialSetupHint(*output)) == std::wstring::npos : status != Tr(L"No active audio output."))
            return Fail("status line not explaining the missing Maximus processing on the output");
    }
    SendMessageW(dlg, WM_COMMAND, IDD_SOUND, 0);
    for (const int id : {IDC_OUT_GAIN, IDC_IN_GAIN, IDC_OUT_PITCH, IDC_IN_PITCH, IDC_OUT_DRIVE, IDC_IN_BIAS, IDC_OUT_DELAY})
        if (!ThumbAtValue(mixer, id)) return Fail("preamp slider drawn off its value on opening");
    for (const int id : {IDC_FX_AMOUNT + MAXIMUS_FX_ECHO, IDC_FX_COLOR})
        if (!ThumbAtValue(effects, id)) return Fail("effect slider drawn off its value on opening");
    if (GetDlgItem(effects, IDC_OUT_GAIN) || GetDlgItem(effects, IDC_OUT_TUBE) || !GetDlgItem(effects, IDC_PREAMP_LINK) ||
        !GetDlgItem(mixer, IDC_PREAMP_RESET))
        return Fail("preamp in the mixer, absent from the effects");
    for (const int id : {IDC_AZIMUTH, IDC_ELEVATION, IDC_ROOM_LEVEL, IDC_WIDTH})
        if (!ThumbAtValue(spatial, id)) return Fail("spatial sound slider drawn off its value on opening");
    if (GetDlgItem(effects, IDC_WIDTH) || GetDlgItem(effects, IDC_AMBIENCE) || !GetDlgItem(spatial, IDC_AMBIENCE))
        return Fail("listening space duplicated in the effects");
    if (!MixerLayout(dlg)) return false;
    if (!FrameResizes(dlg)) return false;
    if (IsWindowEnabled(GetDlgItem(mixer, IDC_SESSION_VOLUME)) || IsWindowEnabled(GetDlgItem(mixer, IDC_MUTE)))
        return Fail("settings enabled without a session selection");
    if (!VisualizerPage(dlg) || !MediaPages(dlg) || !SettingsWindow(dlg)) return false;
    SendMessageW(dlg, WM_COMMAND, IDD_SOUND, 0);
    if (!DefaultFollowsLive()) return Fail("default profile created on opening");
    const auto settle = [&](auto done) { // lets the real autosave timer run
        for (int i = 0; i < 60 && !done(); ++i) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(25);
        }
        return done();
    };
    Composition live;
    SendDlgItemMessageW(sound, IDC_PROFILE, CB_SETCURSEL, MAXIMUS_PROFILE_NIGHT, 0);
    notify(sound, IDC_PROFILE, CBN_SELCHANGE);
    if (!settle([&] { return ReadComposition(live) == ERROR_SUCCESS && live.profile == MAXIMUS_PROFILE_NIGHT; }) ||
        !DefaultFollowsLive()) return Fail("autosave of a list change");
    const auto slide = [](HWND page, int id, int pos) { // drag: TBM_SETPOS does not notify the page
        const HWND bar = GetDlgItem(page, id);
        SendMessageW(bar, TBM_SETPOS, TRUE, pos);
        SendMessageW(page, WM_HSCROLL, MAKEWPARAM(TB_THUMBPOSITION, pos), reinterpret_cast<LPARAM>(bar));
    };
    const auto text = [](HWND page, int id) {
        wchar_t value[32]{};
        GetDlgItemTextW(page, id, value, ARRAYSIZE(value));
        return std::wstring(value);
    };
    slide(spatial, IDC_WIDTH, 140);
    if (!settle([&] { return ReadComposition(live) == ERROR_SUCCESS && live.sound.width_percent == 140; }) ||
        !DefaultFollowsLive() || text(spatial, IDC_WIDTH_VALUE) != TrFormat(L"%d%%", 140))
        return Fail("autosave of a slider and its displayed value");
    slide(mixer, IDC_OUT_GAIN, -6);
    slide(mixer, IDC_IN_PITCH, 7);
    if (text(mixer, IDC_OUT_GAIN_VALUE) != L"\u22126 dB" || text(mixer, IDC_IN_PITCH_VALUE) != L"+7")
        return Fail("signed values of the gain and pitch sliders");
    SendDlgItemMessageW(sound, IDC_PROFILE, CB_SETCURSEL, MAXIMUS_PROFILE_IMMERSION, 0);
    slide(spatial, IDC_WIDTH, 100);
    slide(mixer, IDC_OUT_GAIN, 0);
    slide(mixer, IDC_IN_PITCH, 0);
    flush();
    if (ReadComposition(live) != ERROR_SUCCESS || live.profile != MAXIMUS_PROFILE_IMMERSION || live.sound.width_percent != 100 ||
        live.sound.output_gain_db || live.sound.input_pitch || !DefaultFollowsLive()) return Fail("Enter saves without delay");
    // V1-V3 profiles: old 3-band EQ (bass +6 dB at 200 Hz, treble -3 dB at 4 kHz) converted to 8 bands.
    // The second profile and its mix from those versions are dropped.
    struct LegacyRecord { DWORD mode, profile; maximus_eq::LegacySound sound; DWORD scene3d, preamps; };
    LegacyRecord old{MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_PROFILE_NIGHT,
                     {{1, 0, {6, 0, -3}, {200, 1000, 4000}, {7, 8, 7}}, MAXIMUS_PROFILE_CONCERT, 40, 0, 0, 0, 0, 0, 100, 100}, 0, 0};
    Composition legacy, active;
    const auto upgraded = [&](const wchar_t* store, const wchar_t* name, DWORD bytes) {
        const std::wstring path = std::wstring(L"Software\\MaximusAudio\\") + store;
        const auto& eq = legacy.sound.eq;
        return !RegSetKeyValueW(HKEY_CURRENT_USER, path.c_str(), name, REG_BINARY, &old, bytes) &&
               !LoadComposition(name, legacy) && legacy.profile == MAXIMUS_PROFILE_NIGHT && eq.enabled == 1 &&
               eq.bands == maximus_eq::kDefaultBands && eq.gain_tenths[0] > 50 && eq.gain_tenths[maximus_eq::kDefaultBands - 1] < -20 &&
               !legacy.sound.reserved[0] && !legacy.sound.reserved[1];
    };
    if (!upgraded(L"CompositionsV1", L"V1", offsetof(LegacyRecord, scene3d)) || legacy.scene3d)
        return Fail("migration of V1 profiles to the 8-band equalizer");
    old.scene3d = maximus_settings::SceneCode(3, 5);
    if (!upgraded(L"CompositionsV2", L"V2", offsetof(LegacyRecord, preamps)) ||
        legacy.scene3d != maximus_settings::SceneCode(3, 5) || legacy.preamps) return Fail("migration of V2 3D profiles");
    old.preamps = maximus_settings::PreampPair(MAXIMUS_PREAMP_12AT7, MAXIMUS_PREAMP_12AU7);
    if (!upgraded(L"CompositionsV3", L"V3", sizeof(LegacyRecord)) || legacy.preamps != old.preamps)
        return Fail("migration of V3 profiles with preamps");
    // V4 profile saved with a second profile: still readable, reserved fields reset to zero.
    struct OldSound {
        struct { int32_t enabled, bands; int16_t gain_tenths[16]; } eq;
        MaximusEffectRack fx;
        int32_t reserved[2], output_gain_db, input_gain_db, output_pitch, input_pitch, ambience, ambience_percent, width_percent;
    };
    struct SceneRecord { DWORD mode, profile; OldSound sound; DWORD scene3d, preamps; };
    static_assert(sizeof(SceneRecord) == 124);
    SceneRecord mixed{MAXIMUS_OUTPUT_BINAURAL, MAXIMUS_PROFILE_NIGHT, {{1, 16, {}}, {}, {}, -3, 0, 0, 0, 0, 100, 130}, 4, 1};
    mixed.sound.eq.gain_tenths[15] = 65;
    mixed.sound.fx.output_mask = 1u << MAXIMUS_FX_ECHO;
    mixed.sound.reserved[0] = MAXIMUS_PROFILE_CONCERT;
    mixed.sound.reserved[1] = 40;
    if (RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\MaximusAudio\\CompositionsV4\\Ancien", L"Scene", REG_BINARY,
                        &mixed, sizeof(mixed)) || LoadComposition(L"Ancien", legacy) || legacy.profile != MAXIMUS_PROFILE_NIGHT ||
        legacy.sound.reserved[0] || legacy.sound.reserved[1] || legacy.sound.eq.gain_tenths[15] != 65 ||
        legacy.sound.fx.output_mask != (1u << MAXIMUS_FX_ECHO) || legacy.sound.width_percent != 130 ||
        legacy.scene3d != 4 || legacy.preamps != 1) return Fail("V4 profile with a second profile and effects");
    // An old machine record survives startup and is replaced only on apply. A malformed newer record is not ignored.
    if (RegSetKeyValueW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, L"SoundV2", REG_BINARY, &mixed.sound, sizeof(mixed.sound)) ||
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, L"SoundV3", REG_BINARY, &mixed.sound, sizeof(mixed.sound)) ||
        ReadComposition(active) != ERROR_INVALID_DATA ||
        RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, L"SoundV3") ||
        RestoreDefaultComposition() || ReadComposition(active) || maximus_eq::words(active.sound) != maximus_eq::words(legacy.sound) ||
        ApplyComposition(live) ||
        RegGetValueW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, L"SoundV2", RRF_RT_REG_BINARY, nullptr, nullptr, nullptr) != ERROR_FILE_NOT_FOUND)
        return Fail("machine sound version precedence and migration");
    // The older 32-band variant used the rack bytes for its upper 16 gains.
    int16_t gains32[32]{};
    for (int i = 0; i < 32; ++i) gains32[i] = static_cast<int16_t>(i < 16 ? 60 : -30);
    const auto stored32 = [&](const int16_t* gains) {
        mixed.sound.eq.enabled = 1;
        mixed.sound.eq.bands = 32;
        std::memcpy(mixed.sound.eq.gain_tenths, gains, sizeof(mixed.sound.eq.gain_tenths));
        std::memcpy(&mixed.sound.fx, gains + 16, sizeof(mixed.sound.fx));
        return !RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\MaximusAudio\\CompositionsV4\\Ancien", L"Scene", REG_BINARY,
                                &mixed, sizeof(mixed)) && !LoadComposition(L"Ancien", legacy) &&
               legacy.sound.eq.enabled == 1 && maximus_eq::words(legacy.sound.fx) == maximus_eq::words(MaximusEffectRack{});
    };
    if (!stored32(gains32) || legacy.sound.eq.bands != 32 || !std::equal(gains32, gains32 + 32, legacy.sound.eq.gain_tenths))
        return Fail("migration of all historical 32-band gains");
    const int16_t flat32[32]{};
    if (!stored32(flat32) || legacy.sound.eq.bands != 32 || !maximus_eq::is_flat(legacy.sound.eq))
        return Fail("migration of a flat 32-band curve");
    if (DeleteComposition(L"Ancien") || DeleteComposition(L"V1") || LoadComposition(L"Ancien", legacy) != ERROR_FILE_NOT_FOUND ||
        LoadComposition(L"V1", legacy) != ERROR_FILE_NOT_FOUND || DeleteComposition(L"Ancien") != ERROR_FILE_NOT_FOUND ||
        DeleteComposition(kDefaultComposition) != ERROR_INVALID_PARAMETER || !DefaultFollowsLive())
        return Fail("deletion of custom profiles");
    click(IDC_EDIT_PROFILE);
    wchar_t name[65]{};
    GetDlgItemTextW(sound, IDC_NAME, name, ARRAYSIZE(name));
    if (!wcsstr(name, L"custom")) return Fail("editable copy of the factory preset");
    click(IDC_EQ_ENABLED);
    const auto selectBands = [&](int row) {
        SendDlgItemMessageW(sound, IDC_EQ_BANDS, CB_SETCURSEL, row, 0);
        notify(sound, IDC_EQ_BANDS, CBN_SELCHANGE);
    };
    if (SendDlgItemMessageW(sound, IDC_EQ_BANDS, CB_GETCOUNT, 0, 0) != 4 ||
        text(sound, IDC_EQ_BANDS) != L"8 (0\u20137)") return Fail("eight bands by default");
    selectBands(1);
    if (Curve(sound).bands != 16 || !Curve(sound).enabled) return Fail("switching the equalizer to 16 bands");
    if (!DragEqualizer(sound)) return Fail("equalizer sliders with mouse and keyboard");
    if (!EqualizerFollowsPage(sound)) return Fail("equalizer graph following the page size");
    SendDlgItemMessageW(sound, IDC_PROFILE, CB_SETCURSEL, MAXIMUS_PROFILE_GOD, 0);
    SetDlgItemTextW(sound, IDC_NAME, L"Test studio");
    click(IDC_EFFECTS);
    if (!IsWindowVisible(effects) || IsWindowVisible(sound)) return Fail("navigation to the effects");
    if (!EffectsFollowPage(effects)) return Fail("effects rack following the page size");
    slide(spatial, IDC_WIDTH, 125);
    const auto check = [&](int id) { SendDlgItemMessageW(effects, id, BM_CLICK, 0, 0); };
    check(IDC_FX_OUT + MAXIMUS_FX_ECHO);
    check(IDC_FX_IN + MAXIMUS_FX_CHORUS);
    slide(effects, IDC_FX_AMOUNT + MAXIMUS_FX_CHORUS, 30);
    if (text(effects, IDC_FX_AMOUNT_VALUE + MAXIMUS_FX_ECHO) != TrFormat(L"%d%%", 50) ||
        text(effects, IDC_FX_COLOR_VALUE + MAXIMUS_FX_ECHO) != L"268 ms" ||
        text(effects, IDC_FX_COLOR_VALUE + MAXIMUS_FX_CHORUS) != L"0.55 Hz" ||
        text(effects, IDC_FX_AMOUNT_VALUE + MAXIMUS_FX_CHORUS) != TrFormat(L"%d%%", 30) ||
        !IsWindowEnabled(GetDlgItem(effects, IDC_FX_AMOUNT + MAXIMUS_FX_ECHO)) ||
        IsWindowEnabled(GetDlgItem(effects, IDC_FX_AMOUNT + MAXIMUS_FX_DISTORTION)) ||
        !ThumbAtValue(effects, IDC_FX_AMOUNT + MAXIMUS_FX_CHORUS))
        return Fail("creative effects rack");
    SendDlgItemMessageW(spatial, IDC_SCENE3D, BM_CLICK, 0, 0);
    slide(spatial, IDC_AZIMUTH, 9);
    slide(spatial, IDC_ELEVATION, 7);
    if (text(spatial, IDC_AZIMUTH_VALUE) != TrFormat(L"%d° right", 45) || text(spatial, IDC_ELEVATION_VALUE) != TrFormat(L"%d° up", 45) ||
        !IsWindowEnabled(GetDlgItem(spatial, IDC_AZIMUTH))) return Fail("scene direction sliders");
    // Tubes: drive and bias are grayed without a tube, delay stays adjustable; EL34 exercises the high-order bits.
    if (IsWindowEnabled(GetDlgItem(mixer, IDC_IN_DRIVE)) || IsWindowEnabled(GetDlgItem(mixer, IDC_OUT_BIAS)) ||
        !IsWindowEnabled(GetDlgItem(mixer, IDC_IN_DELAY)) ||
        SendDlgItemMessageW(mixer, IDC_OUT_TUBE, CB_GETCOUNT, 0, 0) != MAXIMUS_PREAMP_COUNT)
        return Fail("tube settings without a preamp");
    SendDlgItemMessageW(mixer, IDC_OUT_TUBE, CB_SETCURSEL, MAXIMUS_PREAMP_EL34, 0);
    notify(mixer, IDC_OUT_TUBE, CBN_SELCHANGE);
    SendDlgItemMessageW(mixer, IDC_IN_TUBE, CB_SETCURSEL, MAXIMUS_PREAMP_12AU7, 0);
    notify(mixer, IDC_IN_TUBE, CBN_SELCHANGE);
    slide(mixer, IDC_OUT_DRIVE, 50);
    slide(mixer, IDC_IN_BIAS, -50);
    slide(mixer, IDC_OUT_DELAY, 120);
    if (text(mixer, IDC_OUT_DRIVE_VALUE) != L"\u00D72.00" || text(mixer, IDC_IN_BIAS_VALUE) != L"\u00D70.50" ||
        text(mixer, IDC_OUT_DELAY_VALUE) != L"120 ms" || !IsWindowEnabled(GetDlgItem(mixer, IDC_IN_DRIVE)) ||
        !IsWindowEnabled(GetDlgItem(mixer, IDC_OUT_BIAS)) || !ThumbAtValue(mixer, IDC_OUT_DELAY))
        return Fail("tube drive, bias and delay");
    // Output and mic side by side on the Devices page; the icon menu gives the list the focus.
    const HWND devices = [&] {
        SendMessageW(dlg, WM_COMMAND, IDD_DEVICES, 0);
        return GetDlgItem(dlg, IDD_DEVICES);
    }();
    for (const int page : {IDC_OUTPUT, IDC_MIC}) {
        SendMessageW(dlg, WM_COMMAND, page, 0);
        HWND child = GetDlgItem(devices, page);
        if (!IsWindowVisible(devices) || !IsWindowVisible(child) || GetParent(child) != devices || !GetDlgItem(child, IDC_VOLUME) ||
            GetFocus() != GetDlgItem(child, IDC_INPUT) || !IsWindowVisible(GetDlgItem(child, IDC_ENDPOINT_EFFECT)) ||
            !IsWindowVisible(GetDlgItem(child, IDC_WINDOWS_PROPERTIES)))
            return Fail("output and mic together on the Devices page");
    }
    RECT left{}, right{};
    GetWindowRect(GetDlgItem(devices, IDC_OUTPUT), &left);
    GetWindowRect(GetDlgItem(devices, IDC_MIC), &right);
    if (left.right > right.left) return Fail("output and mic overlap");
    SendMessageW(dlg, WM_COMMAND, IDD_SOUND, 0);
    click(IDC_SAVE);
    Composition saved;
    bool ok = LoadComposition(L"Test studio", saved) == ERROR_SUCCESS && saved.sound.eq.enabled == 1 &&
              saved.sound.eq.bands == 16 && saved.sound.eq.gain_tenths[0] == 120 && saved.sound.eq.gain_tenths[1] == 30 &&
              saved.profile == MAXIMUS_PROFILE_GOD &&
              saved.preamps == maximus_settings::PreampPair(MAXIMUS_PREAMP_EL34, MAXIMUS_PREAMP_12AU7) &&
              saved.sound.fx.output_preamp.drive == 50 && saved.sound.fx.input_preamp.bias == -50 &&
              saved.sound.fx.output_preamp.delay_ms == 120 && !saved.sound.fx.input_preamp.delay_ms &&
              saved.sound.width_percent == 125 && saved.scene3d == maximus_settings::SceneCode(9, 7) &&
              saved.sound.fx.output_mask == 1u << MAXIMUS_FX_ECHO && saved.sound.fx.input_mask == 1u << MAXIMUS_FX_CHORUS &&
              saved.sound.fx.amount[MAXIMUS_FX_ECHO] == 50 && saved.sound.fx.color[MAXIMUS_FX_ECHO] == 50 &&
              saved.sound.fx.amount[MAXIMUS_FX_CHORUS] == 30 && maximus_eq::valid(saved.sound);
    if (!ok) return Fail("saving the changes made on both pages");
    SendDlgItemMessageW(effects, IDC_NEUTRAL, BM_CLICK, 0, 0);
    if (IsDlgButtonChecked(spatial, IDC_SCENE3D) != BST_CHECKED || SendDlgItemMessageW(spatial, IDC_WIDTH, TBM_GETPOS, 0, 0) != 125 ||
        IsDlgButtonChecked(effects, IDC_FX_OUT + MAXIMUS_FX_ECHO) || IsWindowEnabled(GetDlgItem(effects, IDC_FX_AMOUNT + MAXIMUS_FX_ECHO)) ||
        SendDlgItemMessageW(mixer, IDC_OUT_DELAY, TBM_GETPOS, 0, 0) != 120 || !IsWindowEnabled(GetDlgItem(mixer, IDC_OUT_DRIVE)))
        return Fail("neutral effects without touching the spatial sound or the preamp");
    SendDlgItemMessageW(mixer, IDC_PREAMP_RESET, BM_CLICK, 0, 0);
    if (SendDlgItemMessageW(mixer, IDC_OUT_DELAY, TBM_GETPOS, 0, 0) || IsWindowEnabled(GetDlgItem(mixer, IDC_OUT_DRIVE)) ||
        SendDlgItemMessageW(mixer, IDC_OUT_TUBE, CB_GETCURSEL, 0, 0) || SendDlgItemMessageW(spatial, IDC_WIDTH, TBM_GETPOS, 0, 0) != 125)
        return Fail("neutral preamp in the mixer");
    SendDlgItemMessageW(spatial, IDC_SCENE3D, BM_CLICK, 0, 0);
    click(IDC_EQ_RESET);
    flush();
    ok = ok && ReadComposition(active) == ERROR_SUCCESS && active.sound.eq.bands == 16 && maximus_eq::is_flat(active.sound.eq) &&
         active.preamps == 0 && active.scene3d == 0 && active.sound.width_percent == 125 &&
         maximus_eq::words(active.sound.fx) == maximus_eq::words(MaximusEffectRack{}) && DefaultFollowsLive();
    if (!ok) return Fail("autosave of the reset and of the default profile");
    click(IDC_EDIT_PROFILE);
    ok = ok && ReadComposition(active) == ERROR_SUCCESS && SameScene(active, saved) && DefaultFollowsLive() &&
         SendDlgItemMessageW(mixer, IDC_OUT_TUBE, CB_GETCURSEL, 0, 0) == MAXIMUS_PREAMP_EL34 &&
         SendDlgItemMessageW(mixer, IDC_IN_TUBE, CB_GETCURSEL, 0, 0) == MAXIMUS_PREAMP_12AU7 &&
         SendDlgItemMessageW(mixer, IDC_OUT_DELAY, TBM_GETPOS, 0, 0) == 120 && text(mixer, IDC_IN_BIAS_VALUE) == L"\u00D70.50" &&
         Curve(sound).gain_tenths[0] == 120 && text(sound, IDC_EQ_BANDS) == L"16 (0\u201315)" &&
         IsDlgButtonChecked(effects, IDC_FX_OUT + MAXIMUS_FX_ECHO) == BST_CHECKED &&
         IsDlgButtonChecked(effects, IDC_FX_IN + MAXIMUS_FX_CHORUS) == BST_CHECKED;
    if (!ok) return Fail("Edit must load the profile and activate it live");
    click(IDC_EQ_RESET);
    flush();
    SetDlgItemTextW(sound, IDC_NAME, L"");
    const auto row = SendDlgItemMessageW(sound, IDC_NAME, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
                                         reinterpret_cast<LPARAM>(L"Test studio"));
    SendDlgItemMessageW(sound, IDC_NAME, CB_SETCURSEL, row, 0);
    notify(sound, IDC_NAME, CBN_SELENDOK);
    ok = ok && row >= 0 && ReadComposition(active) == ERROR_SUCCESS && SameScene(active, saved) && DefaultFollowsLive() &&
         text(sound, IDC_NAME) == L"Test studio";
    for (int index : {2, 3}) {
        const int n = index == 2 ? 24 : 32;
        const auto previous = Curve(sound);
        selectBands(index);
        const auto resized = Curve(sound);
        if (text(sound, IDC_EQ_BANDS) != (n == 24 ? L"24 (0\u201323)" : L"32 (0\u201331)") ||
            resized.bands != n || resized.enabled != previous.enabled || resized.gain_tenths[0] != previous.gain_tenths[0] ||
            resized.gain_tenths[n - 1] != previous.gain_tenths[previous.bands - 1]) return Fail("resampling to a finer layout");
        SendDlgItemMessageW(sound, IDC_EQ_PRESET, CB_SETCURSEL, 2, 0); // Treble boost
        notify(sound, IDC_EQ_PRESET, CBN_SELCHANGE);
        const auto preset = Curve(sound);
        if (!preset.enabled || preset.bands != n || preset.gain_tenths[n - 1] <= 0 ||
            SendDlgItemMessageW(sound, IDC_EQ_PRESET, CB_GETCURSEL, 0, 0) != 2) return Fail("preset at selected resolution");
        SendDlgItemMessageW(sound, IDC_EQ_GRAPH, WM_KEYDOWN, VK_END, 0);
        SendDlgItemMessageW(sound, IDC_EQ_GRAPH, WM_KEYDOWN, VK_PRIOR, 0);
        flush();
        Composition reopened;
        if (ReadComposition(active) || active.sound.eq.bands != n || active.sound.eq.gain_tenths[n - 1] != preset.gain_tenths[n - 1] + 30 ||
            maximus_eq::words(active.sound.fx) != maximus_eq::words(saved.sound.fx) || !DefaultFollowsLive() ||
            SendDlgItemMessageW(sound, IDC_EQ_PRESET, CB_GETCURSEL, 0, 0) != CB_ERR || SaveComposition(L"Fine EQ", active) ||
            LoadComposition(L"Fine EQ", reopened) || !SameScene(reopened, active)) return Fail("last band, effects and profile round trip");
    }
    const auto fine = Curve(sound);
    click(IDC_EQ_ENABLED);
    selectBands(0);
    const auto coarse = Curve(sound);
    if (coarse.bands != 8 || coarse.enabled || coarse.gain_tenths[7] != fine.gain_tenths[31] ||
        coarse.gain_tenths[4] != std::lround((2 * fine.gain_tenths[17] + 5 * fine.gain_tenths[18]) / 7.0) ||
        !maximus_eq::valid(coarse)) return Fail("downsampling a bypassed 32-band curve without stale gains");
    click(IDC_EDIT_PROFILE);
    click(IDC_EQ_ENABLED);
    flush();
    ok = ok && ReadComposition(active) == ERROR_SUCCESS && active.sound.eq.enabled == 0 &&
         active.sound.eq.gain_tenths[0] == 120 && DefaultFollowsLive();
    ok = ok && SetEqualizerEnabled(true) == ERROR_SUCCESS && ReadComposition(active) == ERROR_SUCCESS &&
         SameScene(active, saved) && DefaultFollowsLive();
    if (!ok) return Fail("applying, recalling and quickly enabling the EQ");
    Composition remembered;
    if (RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, maximus_settings::kSoundValue) != ERROR_SUCCESS ||
        RestoreDefaultComposition() != ERROR_SUCCESS || ReadComposition(active) != ERROR_SUCCESS ||
        LoadComposition(kDefaultComposition, remembered) != ERROR_SUCCESS || !SameScene(active, remembered) ||
        !SameScene(active, saved)) return Fail("restoring the default profile after reinstall");
    if (!EndpointSwitchesFollowDefault()) return Fail("per-output switches in the default profile");
    if (!PowerButton(dlg) || !HidesToTray(dlg) || !SettingsLanguageToTray(dlg)) return false;
    SetDlgItemTextW(sound, IDC_NAME, kDefaultComposition);
    click(IDC_DELETE);
    if (LoadComposition(kDefaultComposition, remembered) != ERROR_SUCCESS) return Fail("default profile protected");
    SetDlgItemTextW(sound, IDC_NAME, L"Test studio");
    const UINT_PTR confirm = SetTimer(nullptr, 0, 50, Confirm);
    click(IDC_DELETE);
    KillTimer(nullptr, confirm);
    Composition gone;
    if (LoadComposition(L"Test studio", gone) != ERROR_FILE_NOT_FOUND ||
        SendDlgItemMessageW(sound, IDC_NAME, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
                            reinterpret_cast<LPARAM>(L"Test studio")) != CB_ERR ||
        ReadComposition(active) != ERROR_SUCCESS || !SameScene(active, saved) || !DefaultFollowsLive())
        return Fail("deleting a custom profile from the studio");
    return DefaultSaveFailureReported(dlg);
}

void CALLBACK Drive(HWND owner, UINT, UINT_PTR id, DWORD) {
    if (!active || !IsWindowVisible(active)) return;
    KillTimer(owner, id);
    passed = liveDrive ? liveDrive(active) : target ? ExerciseSessions(active) : Exercise(active);
    if (active) SendMessageW(active, WM_CLOSE, 0, 0);
}

bool Run() {
    Endpoint output;
    output.guid = L"{ffffffff-0000-4000-8000-0000000000aa}";
    SpatialInfo spatial;
    spatial.available = true;
    output.pack.state = PackState::Unsupported;
    if (SpatialSetupFor(output) != MaximusSpatialSetup::NoPath || SpatialSetupHint(output).empty() ||
        CurrentSelection(output, {}, spatial).kind != SelectionKind::Off)
        return Fail("studio alone without an APO");
    output.pack.state = PackState::NotSelected;
    if (SpatialSetupFor(output) != MaximusSpatialSetup::ChoosePack ||
        CurrentSelection(output, {}, spatial).kind != SelectionKind::Off)
        return Fail("pack offered but not selected");
    output.pack.state = PackState::Selected;
    output.sysFxDisabled = true;
    if (SpatialSetupFor(output) != MaximusSpatialSetup::EnableEnhancements ||
        CurrentSelection(output, {}, spatial).kind != SelectionKind::Off)
        return Fail("audio enhancements turned off");
    output.sysFxDisabled = false;
    if (SpatialSetupFor(output) != MaximusSpatialSetup::Ready || CurrentSelection(output, {}, spatial).kind != SelectionKind::Maximus)
        return Fail("3D activation with the pack selected");
    spatial.defaultFormat = L"{01234567-89ab-cdef-0123-456789abcdef}";
    if (CurrentSelection(output, {}, spatial).kind != SelectionKind::WindowsFormat)
        return Fail("the active Windows format keeps priority");
    output.pack.state = PackState::Unsupported;
    output.maximusInstalled = true;
    if (SpatialSetupFor(output) != MaximusSpatialSetup::Ready) return Fail("classic attachment without a pack");
    HWND owner = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    if (!owner) return false;
    const bool ok = SetTimer(owner, 1, 50, Drive) &&
        RunStudio(GetModuleHandleW(nullptr), owner, active) == IDCANCEL && passed && !active && IsWindowEnabled(owner);
    CloseVisualizerOverlay(); // may still be open after a failed step
    karaoke::Shutdown();
    DestroyWindow(owner);
    return ok;
}

int RunSessions() {
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr)) hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (hr == E_NOTFOUND || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
        std::puts("WASAPI: no active output; integration test not run.");
        return 77;
    }
    PrivateSession first, other;
    if (SUCCEEDED(hr)) hr = first.Open(device.Get());
    if (SUCCEEDED(hr)) hr = other.Open(device.Get());
    if (FAILED(hr)) {
        std::fprintf(stderr, "WASAPI initialization: 0x%08lX\n", static_cast<unsigned long>(hr));
        return 1;
    }
    target = &first;
    witness = &other;
    const bool ok = Run();
    target = witness = nullptr;
    return ok ? 0 : 1;
}

// ---------------------------------------------------------------- IPTV, live (not a CTest test: needs the Internet)
// --iptv-live <slug>...: updates the real lists ("all" for every country) as the Update list button does, from Free-TV and
// iptv-org, then plays channels kept by each list in the Player, to show that a link the update kept really plays.
std::vector<std::pair<media::Entry, iptv::Verdict>> liveChannels;

const char* VerdictName(iptv::Verdict verdict) {
    switch (verdict) {
    case iptv::Verdict::Stream: return "stream";
    case iptv::Verdict::Hls: return "HLS";
    case iptv::Verdict::EncryptedHls: return "HLS AES-128";
    case iptv::Verdict::Dash: return "DASH";
    case iptv::Verdict::WebPage: return "web page";
    case iptv::Verdict::File: return "file";
    default: return "dead";
    }
}

bool PlayLiveChannels(HWND dlg) {
    SendMessageW(dlg, WM_COMMAND, IDD_PLAYER, 0);
    const HWND player = GetDlgItem(dlg, IDD_PLAYER);
    const HWND url = GetDlgItem(player, IDC_PLAYER_URL), panel = GetDlgItem(player, IDC_PLAYER_VIDEO);
    const std::wstring playing = TrFormat(L"Playing: %ls", L"");
    const auto failed = [](const std::wstring& status) {
        return status == Tr(L"Network error: the stream cannot be reached.") ||
               status == Tr(L"Unsupported format or address. Web page opens the link in your browser.") ||
               status.starts_with(L"Playback error") || status.starts_with(L"Link unavailable") || status.starts_with(L"Playlist unavailable");
    };
    size_t played = 0;
    for (const auto& [channel, verdict] : liveChannels) {
        SetWindowTextW(url, channel.url.c_str());
        SetFocus(url);
        const ULONGLONG start = GetTickCount64();
        SendMessageW(dlg, WM_COMMAND, IDOK, 0);
        std::wstring status;
        const bool started = PumpUntil([&] {
            status = ItemText(player, IDC_PLAYER_STATUS);
            return status.starts_with(playing) || failed(status);
        }, 30000) && status.starts_with(playing);
        const double seconds = static_cast<double>(GetTickCount64() - start) / 1000.0;
        // Fifteen more seconds: the Media Engine reports WAITING ("Buffering…") as soon as a stream runs out of data.
        int playingTicks = 0, ticks = 0;
        const ULONGLONG watch = GetTickCount64();
        while (started && GetTickCount64() - watch < 15000) {
            PumpUntil([] { return false; }, 250);
            ++ticks;
            playingTicks += ItemText(player, IDC_PLAYER_STATUS).starts_with(playing);
        }
        const std::wstring later = ItemText(player, IDC_PLAYER_STATUS);
        const bool picture = video::Picture(panel), sound = video::Visual(panel);
        const int share = ticks ? playingTicks * 100 / ticks : 0;
        const bool plays = started && later.starts_with(playing) && (picture || sound) && share >= 90;
        played += plays;
        std::printf("  %s  %s  [%s, %s]: \"%s\" after %.1f s; playing %d%% of the next 15 s, then \"%s\"; %s.\n",
                    plays ? "PLAYS" : "FAILS", net::WideToUtf8(iptv::Describe(channel.title).name).c_str(), VerdictName(verdict),
                    net::WideToUtf8(media::LinkHost(channel.url)).c_str(), net::WideToUtf8(status).c_str(), seconds, share,
                    net::WideToUtf8(later).c_str(), picture ? "video picture shown" : sound ? "audio only" : "nothing shown");
        std::fflush(stdout);
        SendDlgItemMessageW(player, IDC_PLAYER_STOP, BM_CLICK, 0, 0);
    }
    const bool ok = played * 4 >= liveChannels.size() * 3;
    std::printf("[%s IPTV live] %zu of %zu channels kept by the updates play in the Player (Media Engine).\n", ok ? "OK" : "FAIL", played,
                liveChannels.size());
    return ok;
}

int RunIptvLive(int count, wchar_t** slugs) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    SetConsoleOutputCP(CP_UTF8); // channel names and statuses are printed in UTF-8
    // The updated lists go to a private folder: the user's own copies stay as they are.
    const auto folder = std::filesystem::temp_directory_path() / (L"maximus-iptv-live-" + std::to_wstring(GetCurrentProcessId()));
    iptv::SetCacheDirectory(folder);
    bool ok = true;
    for (int i = 0; i < count; ++i) {
        const std::wstring slug = !wcscmp(slugs[i], L"all") ? std::wstring() : std::wstring(slugs[i]);
        const auto sources = iptv::Sources(slug);
        iptv::UpdateProgress progress;
        const ULONGLONG start = GetTickCount64();
        const iptv::UpdateResult result = iptv::Update(sources, slug.empty(), progress);
        const double seconds = static_cast<double>(GetTickCount64() - start) / 1000.0;
        std::printf("%ls: %zu of %zu lists read", slugs[i], result.sources, sources.size());
        for (const auto& source : sources) std::printf(" [%ls%ls%ls]", source.url.c_str(), source.category.empty() ? L"" : L", category ",
                                                       source.category.c_str());
        std::printf("\n  %zu links tested in %.1f s: %zu channels kept, %zu dead links and %zu duplicates removed.\n", result.tested,
                    seconds, result.channels.size(), result.dead, result.duplicates);
        if (!result.sources || result.channels.empty()) {
            std::fprintf(stderr, "  Failure: no channel kept (0x%08lX).\n", static_cast<unsigned long>(result.error));
            ok = false;
            continue;
        }
        // Three channels spread over the list, among those the Media Engine opens itself (not web pages).
        std::vector<std::pair<media::Entry, iptv::Verdict>> streams;
        const std::atomic<bool> running{false};
        for (size_t k = 0, picked = 0; k < 3 && picked < result.channels.size(); ++k) {
            for (size_t j = k * result.channels.size() / 3; j < result.channels.size(); ++j) {
                const media::Entry& channel = result.channels[j];
                if (media::ClassifyLink(channel.url) == media::LinkKind::WebPage) continue;
                if (std::any_of(streams.begin(), streams.end(), [&](const auto& s) { return s.first.url == channel.url; })) continue;
                streams.emplace_back(channel, iptv::ProbeChannel(channel.url, running));
                ++picked;
                break;
            }
        }
        liveChannels.insert(liveChannels.end(), streams.begin(), streams.end());
    }
    if (!liveChannels.empty()) {
        std::printf("Playing %zu of the channels kept:\n", liveChannels.size());
        HWND owner = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
        liveDrive = PlayLiveChannels;
        ok = owner && SetTimer(owner, 1, 50, Drive) && RunStudio(GetModuleHandleW(nullptr), owner, active) == IDCANCEL && passed && ok;
        liveDrive = nullptr;
        CloseVisualizerOverlay();
        karaoke::Shutdown();
        if (owner) DestroyWindow(owner);
    }
    iptv::SetCacheDirectory({});
    std::error_code ignored;
    std::filesystem::remove_all(folder, ignored);
    CoUninitialize();
    return ok ? 0 : 1;
}

// ---------------------------------------------------------------- Player search, live (not a CTest test: needs the Internet)
// --search-live <query>...: each query, typed as given (any script), is searched on every online source of the Player through
// online::Search, as the Player does; then the Player itself searches Podcasts, Audius and the Internet Archive and plays
// their first results in the Media Engine (an Audius stream follows a redirect, an Archive item becomes a playlist).
std::vector<std::wstring> liveQueries;

std::string Utf8(std::wstring_view text) { return net::WideToUtf8(text); }

bool PlayLiveSearches(HWND dlg) {
    SendMessageW(dlg, WM_COMMAND, IDD_PLAYER, 0);
    const HWND player = GetDlgItem(dlg, IDD_PLAYER);
    const HWND source = GetDlgItem(player, IDC_PLAYER_SOURCE), search = GetDlgItem(player, IDC_PLAYER_SEARCH);
    const HWND list = GetDlgItem(player, IDC_PLAYER_STATIONS), panel = GetDlgItem(player, IDC_PLAYER_VIDEO);
    const auto notify = [&](HWND control, int id, int code) {
        SendMessageW(player, WM_COMMAND, MAKEWPARAM(id, code), reinterpret_cast<LPARAM>(control));
    };
    const auto rows = [&] { return static_cast<int>(SendMessageW(list, LB_GETCOUNT, 0, 0)); };
    const auto row = [&](int index) {
        std::wstring text(static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(list, LB_GETTEXTLEN, static_cast<WPARAM>(index), 0))) + 1, L'\0');
        text.resize(static_cast<size_t>(std::max<LRESULT>(
            0, SendMessageW(list, LB_GETTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data())))));
        return text;
    };
    const auto status = [dlg] { return ItemText(dlg, IDC_STATUS); };
    const auto playerStatus = [player] { return ItemText(player, IDC_PLAYER_STATUS); };
    const auto position = [&] {
        std::wstring value = ItemText(player, IDC_PLAYER_TIME);
        const size_t separator = value.find(L' ');
        if (separator != std::wstring::npos) value.resize(separator);
        double seconds = 0.0;
        size_t start = 0;
        for (int fields = 0; fields < 3; ++fields) {
            const size_t colon = value.find(L':', start);
            const std::wstring part(value.substr(start, colon == std::wstring::npos ? std::wstring::npos : colon - start));
            wchar_t* end = nullptr;
            const double number = std::wcstod(part.c_str(), &end);
            if (part.empty() || !end || *end || !std::isfinite(number) || number < 0.0) return -1.0;
            seconds = seconds * 60.0 + number;
            if (colon == std::wstring::npos) return seconds;
            start = colon + 1;
        }
        return -1.0;
    };
    const std::wstring playing = TrFormat(L"Playing: %ls", L"");
    const auto failed = [](const std::wstring& text) {
        return text == Tr(L"Network error: the stream cannot be reached.") ||
               text == Tr(L"Unsupported format or address. Web page opens the link in your browser.") ||
               text == Tr(L"This playlist contains no playable link.") || text.starts_with(L"Playback error") ||
               text.starts_with(L"Link unavailable") || text.starts_with(L"Playlist unavailable");
    };
    struct Catalog {
        int index;
        const wchar_t* name;
    };
    constexpr Catalog kCatalogs[] = {{5, L"Podcasts"}, {6, L"Audius"}, {7, L"Internet Archive"}};
    bool ok = true;
    for (const std::wstring& query : liveQueries) {
        const bool requireRelevant = text::FoldKey(query) == L"dualipa";
        for (const Catalog& catalog : kCatalogs) {
            SendMessageW(source, CB_SETCURSEL, static_cast<WPARAM>(catalog.index), 0);
            notify(source, IDC_PLAYER_SOURCE, CBN_SELCHANGE);
            SetWindowTextW(search, query.c_str());
            SendDlgItemMessageW(player, IDC_PLAYER_FIND, BM_CLICK, 0, 0);
            // The list says what the search gave (the source change empties it, Find shows the waiting row); the status line
            // may already tell something else.
            const std::wstring waiting = TrFormat(L"Searching %ls…", catalog.name), idle = Tr(L"Enter something to search.");
            const std::wstring searchFailed = TrFormat(L"%ls search failed: %ls", catalog.name, L"");
            const std::wstring unreachable = TrFormat(L"Cannot reach %ls: check your Internet connection.", catalog.name);
            const bool answered = PumpUntil([&] { return rows() > 0 && row(0) != waiting && row(0) != idle; }, 20000);
            const std::wstring first = rows() > 0 ? row(0) : std::wstring();
            const bool message = answered && rows() == 1 && (first == Tr(L"No result.") || first.starts_with(searchFailed) || first == unreachable);
            const std::wstring found = !answered ? L"no answer in 20 s (list \"" + first + L"\")"
                                       : message ? first
                                                 : std::to_wstring(rows()) + L" results";
            std::printf("Player, %ls, \"%s\": %s (status \"%s\")\n", catalog.name, Utf8(query).c_str(), Utf8(found).c_str(), Utf8(status()).c_str());
            if (!answered || message) {
                if (requireRelevant)
                    std::printf("  NO RELEVANT RESULT: the reference query requires a matching item, not an empty or error response.\n");
                ok = ok && answered && first == Tr(L"No result.") && !requireRelevant;
                continue;
            }
            const bool relevantFound = !requireRelevant ||
                                       [&] {
                                           for (int i = 0; i < rows(); ++i)
                                               if (text::Contains(row(i), query)) return true;
                                           return false;
                                       }();
            if (!relevantFound) {
                std::printf("  NO RELEVANT RESULT: no catalog item matches \"%s\".\n", Utf8(query).c_str());
                ok = false;
                continue;
            }
            bool played = false;
            for (int i = 0; i < std::min(rows(), 3) && !played; ++i) {
                const std::wstring label = row(i);
                if (requireRelevant && !text::Contains(label, query)) continue;
                SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(i), 0);
                notify(list, IDC_PLAYER_STATIONS, LBN_SELCHANGE);
                const std::wstring link = ItemText(player, IDC_PLAYER_URL);
                const ULONGLONG start = GetTickCount64();
                notify(list, IDC_PLAYER_STATIONS, LBN_DBLCLK);
                std::wstring state;
                const bool started = PumpUntil([&] {
                    state = playerStatus();
                    return state.starts_with(playing) || failed(state);
                }, 40000) && state.starts_with(playing);
                const double positionBefore = started ? position() : -1.0;
                const double seconds = static_cast<double>(GetTickCount64() - start) / 1000.0;
                int playingTicks = 0, ticks = 0;
                const ULONGLONG watch = GetTickCount64();
                while (started && GetTickCount64() - watch < 8000) {
                    PumpUntil([] { return false; }, 250);
                    ++ticks;
                    playingTicks += playerStatus().starts_with(playing);
                }
                const bool picture = video::Picture(panel), sound = video::Visual(panel);
                const int share = ticks ? playingTicks * 100 / ticks : 0;
                const double positionAfter = position();
                const double advanced = positionBefore >= 0.0 && positionAfter >= positionBefore ? positionAfter - positionBefore : 0.0;
                played = started && share >= 90 && advanced >= 6.0;
                std::printf("  %s  row %d \"%s\" (%s): \"%s\" after %.1f s; playing %d%%, clock +%.1f s over 8 s; %s.\n",
                            played ? "PLAYS" : "FAILS", i + 1, Utf8(label).c_str(), Utf8(media::LinkHost(link)).c_str(),
                            Utf8(state).c_str(), seconds, share, advanced,
                            picture ? "video picture shown" : sound ? "sound shown by the visualizer" : "nothing shown");
                std::fflush(stdout);
                SendDlgItemMessageW(player, IDC_PLAYER_STOP, BM_CLICK, 0, 0);
            }
            if (!played) std::printf("  PLAYBACK NOT VERIFIED: the status or media clock did not meet the playback threshold.\n");
            ok = ok && played;
        }
    }
    SendMessageW(source, CB_SETCURSEL, 0, 0);
    notify(source, IDC_PLAYER_SOURCE, CBN_SELCHANGE);
    std::printf("[%s Search live] Player searches and playback of Podcasts, Audius and Internet Archive results.\n", ok ? "OK" : "FAIL");
    return ok;
}

int RunSearchLive(int count, wchar_t** queries) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    SetConsoleOutputCP(CP_UTF8); // titles in every script are printed in UTF-8
    constexpr online::Service kServices[] = {online::Service::YouTube, online::Service::SoundCloud, online::Service::Twitch,
                                             online::Service::Podcasts, online::Service::Audius,    online::Service::Archive};
    bool ok = true;
    for (int q = 0; q < count; ++q) {
        const std::wstring typed = queries[q];
        std::wstring cleaned;
        online::ClassifyTyped(typed, cleaned);
        std::printf("Query \"%s\" (%zu UTF-16 units, %zu characters), searched as \"%s\":\n", Utf8(typed).c_str(), typed.size(),
                    text::Graphemes(typed), Utf8(cleaned).c_str());
        std::printf("  requests: %s\n            %s\n", Utf8(online::PodcastSearchUrl(cleaned)).c_str(), Utf8(online::AudiusSearchUrl(cleaned)).c_str());
        for (const online::Service service : kServices) {
            std::vector<online::SearchResult> results;
            std::wstring error;
            const ULONGLONG start = GetTickCount64();
            const HRESULT hr = online::Search(service, online::TwitchKind::Channels, typed, true, results, error);
            const double seconds = static_cast<double>(GetTickCount64() - start) / 1000.0;
            std::printf("  %-16s ", Utf8(online::ServiceName(service)).c_str());
            if (FAILED(hr)) {
                std::printf("FAILED 0x%08lX %s (%.1f s)\n", static_cast<unsigned long>(hr), Utf8(error).c_str(), seconds);
                ok = ok && !online::IsCatalog(service); // the site endpoints may change; the open APIs must answer
                continue;
            }
            const bool wellFormed = std::all_of(results.begin(), results.end(), [](const online::SearchResult& r) {
                return text::IsWellFormed(r.title) && text::Nfc(r.title) == r.title && text::IsWellFormed(r.author) && media::IsWebLink(r.url);
            });
            const bool requireRelevant = text::FoldKey(typed) == L"dualipa" && online::IsCatalog(service);
            const bool relevant = std::any_of(results.begin(), results.end(), [&](const online::SearchResult& result) {
                return text::Contains(result.title + L" " + result.author, cleaned);
            });
            ok = ok && wellFormed && (!requireRelevant || relevant);
            std::printf("%zu results in %.1f s%s%s\n", results.size(), seconds, wellFormed ? "" : " (MALFORMED TEXT OR LINK)",
                        requireRelevant && !relevant ? " (NO RELEVANT MATCH)" : results.empty() ? " (EMPTY RESPONSE)" : "");
            for (size_t i = 0; i < std::min<size_t>(results.size(), 3); ++i)
                std::printf("      %zu. %s  \u00B7  %s  \u00B7  %s  [%s]\n", i + 1, Utf8(results[i].title).c_str(), Utf8(results[i].author).c_str(),
                            Utf8(results[i].detail).c_str(), Utf8(media::LinkHost(results[i].url)).c_str());
            if (service == online::Service::Archive && !results.empty()) {
                media::Playlist playlist;
                const HRESULT resolved = online::ResolveArchive(results[0].id, playlist, error);
                std::printf("      item %s: %zu playable files (0x%08lX)%s%s\n", Utf8(results[0].id).c_str(), playlist.entries.size(),
                            static_cast<unsigned long>(resolved), playlist.entries.empty() ? "" : ", first: ",
                            playlist.entries.empty() ? "" : Utf8(playlist.entries[0].title).c_str());
            }
        }
        liveQueries.push_back(typed);
    }
    std::fflush(stdout);
    HWND owner = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    liveDrive = PlayLiveSearches;
    ok = owner && SetTimer(owner, 1, 50, Drive) && RunStudio(GetModuleHandleW(nullptr), owner, active) == IDCANCEL && passed && ok;
    liveDrive = nullptr;
    CloseVisualizerOverlay();
    karaoke::Shutdown();
    if (owner) DestroyWindow(owner);
    CoUninitialize();
    std::printf("[%s Search live] %d quer%s on six services and in the Player.\n", ok ? "OK" : "FAIL", count, count == 1 ? "y" : "ies");
    return ok ? 0 : 1;
}

// ---------------------------------------------------------------- Interface language
// Catalogs (locales\*.po): structure, format fields, unused entries and coverage of the texts passed to Tr, TrFormat or
// TrNoop in src\studio, of the .rc dialogs and of the installer; embedded catalogs against the files; language matching.
std::wstring ReadUtf8(const std::filesystem::path& file) {
    std::ifstream stream(file, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    std::wstring text(bytes.size(), L'\0');
    text.resize(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()),
                                                        text.data(), static_cast<int>(text.size()))));
    return text;
}

bool Unescape(std::wstring_view raw, std::wstring& text) {
    text.clear();
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != L'\\') { text += raw[i]; continue; }
        if (++i == raw.size()) return false;
        switch (raw[i]) {
        case L'\\': text += L'\\'; break;
        case L'"': text += L'"'; break;
        case L'n': text += L'\n'; break;
        case L'r': text += L'\r'; break;
        case L't': text += L'\t'; break;
        default: return false; // any other escape: write the character itself in the source
        }
    }
    return true;
}

// Installer texts are PowerShell literals: 'it''s' or "line`n".
bool UnescapePowerShell(std::wstring_view raw, bool doubleQuoted, std::wstring& text) {
    text.clear();
    for (size_t i = 0; i < raw.size(); ++i) {
        if (!doubleQuoted) {
            if (raw[i] == L'\'' && i + 1 < raw.size() && raw[i + 1] == L'\'') ++i;
            text += raw[i];
            continue;
        }
        if (raw[i] == L'$') return false; // an expression, not a literal
        if (raw[i] != L'`') { text += raw[i]; continue; }
        if (++i == raw.size()) return false;
        switch (raw[i]) {
        case L'n': text += L'\n'; break;
        case L't': text += L'\t'; break;
        case L'r': text += L'\r'; break;
        case L'`': case L'"': case L'\'': case L'$': text += raw[i]; break;
        default: return false;
        }
    }
    return true;
}

// printf specifiers in order, then the .NET fields ({0}) sorted: a translation may reorder the fields, not the specifiers.
std::vector<std::wstring> FormatSpecifiers(const std::wstring& text) {
    static const std::wregex specifier(
        LR"(%(?:%|[-+ #0]*(?:\d+|\*)?(?:\.(?:\d+|\*))?(?:hh|h|ll|l|L|I64|I32|I|z|j|t|w)?[diouxXeEfgGaAcCsSpn]))");
    static const std::wregex field(LR"(\{\d+\})");
    std::vector<std::wstring> list, fields;
    for (std::wsregex_iterator it(text.begin(), text.end(), specifier), end; it != end; ++it)
        if (it->str() != L"%%") list.push_back(it->str());
    for (std::wsregex_iterator it(text.begin(), text.end(), field), end; it != end; ++it) fields.push_back(it->str());
    std::sort(fields.begin(), fields.end());
    list.insert(list.end(), fields.begin(), fields.end());
    return list;
}

INT_PTR CALLBACK PlainDialog(HWND, UINT, WPARAM, LPARAM) { return FALSE; }

int RunLanguage(const std::filesystem::path& source) {
    int failures = 0;
    const auto fail = [&](const std::wstring& what) {
        // UTF-8: accented texts stay readable in the ctest output.
        std::string utf8(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, what.c_str(), -1, nullptr, 0, nullptr, nullptr)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, what.c_str(), -1, utf8.data(), static_cast<int>(utf8.size()), nullptr, nullptr);
        std::fprintf(stderr, "Failure: %s\n", utf8.c_str());
        ++failures;
    };

    {
        const std::string header = "msgid \"\"\nmsgstr \"\"\n\"Language: xx-YY\\n\"\n\"Language-Name: Test\\n\"\n\n";
        Catalog parsed;
        std::wstring error;
        // BOM, CRLF, a fuzzy entry (counts as untranslated), continuation lines and escapes.
        const std::string good = std::string("\xEF\xBB\xBF") + header + "#, fuzzy\nmsgid \"Guessed\"\nmsgstr \"Guess\"\n\n" +
                                 "msgid \"Two\\n\"\r\n\"lines %d\"\r\nmsgstr \"Deux\\n\"\r\n\"lignes %d\"\r\n";
        if (!ParseCatalog(good, parsed, &error) || parsed.tag != L"xx-YY" || parsed.name != L"Test" || parsed.entries.size() != 2 ||
            !parsed.entries[0].translated.empty() || parsed.entries[1].english != L"Two\nlines %d" ||
            parsed.entries[1].translated != L"Deux\nlignes %d")
            fail(L"ParseCatalog rejects or misreads a valid catalog: " + error);
        const struct {
            std::string text;
            const wchar_t* message;
        } invalid[] = {
            {"msgid \"A\"\nmsgstr \"B\"\n", L"valid Language"},
            {"msgid \"\"\nmsgstr \"Language: xx\\n\"\n", L"Language-Name"},
            {"msgid \"\"\nmsgstr \"Language: x x\\nLanguage-Name: T\\n\"\n", L"valid Language"},
            {header + "msgid \"A\"\n", L"msgid without msgstr"},
            {header + "msgstr \"A\"\n", L"msgstr without msgid"},
            {header + "msgctxt \"c\"\nmsgid \"A\"\nmsgstr \"B\"\n", L"not supported"},
            {header + "msgid \"A\nmsgstr \"B\"\n", L"malformed msgid"},
            {header + "msgid \"A\"\nmsgstr \"B\\q\"\n", L"malformed msgstr"},
            {header + "bogus\n", L"unexpected text"},
            {header + "msgid \"\"\nmsgstr \"\"\n", L"second header"},
            {"\xFF\xFE", L"UTF-8"},
        };
        for (const auto& bad : invalid)
            if (ParseCatalog(bad.text, parsed, &error) || error.find(bad.message) == std::wstring::npos)
                fail(std::wstring(L"ParseCatalog accepts or misreports: ") + bad.message);
    }

    struct File {
        std::wstring stem;
        Catalog catalog;
    };
    std::vector<File> files;
    const std::filesystem::path folder = source / L"locales";
    if (std::filesystem::exists(folder / L"en.po")) fail(L"locales\\en.po: English is the source language, not a catalog");
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        if (entry.path().extension() != L".po") continue;
        File file{entry.path().stem().wstring(), {}};
        const std::wstring name = entry.path().filename().wstring();
        std::ifstream stream(entry.path(), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        std::wstring error;
        if (!ParseCatalog(bytes, file.catalog, &error)) {
            fail(name + L": " + error);
            continue;
        }
        if (file.stem != file.catalog.tag) fail(name + L": the header Language is " + file.catalog.tag);
        files.push_back(std::move(file));
    }
    std::sort(files.begin(), files.end(),
              [](const File& a, const File& b) { return _wcsicmp(a.stem.c_str(), b.stem.c_str()) < 0; });
    if (files.size() + 2 > kMaxLanguageChoices) fail(L"too many catalogs for the language list");
    // French is the reference catalog: it must translate every text; the others may fall back to English.
    std::map<std::wstring, std::wstring> french;
    const auto reference = std::find_if(files.begin(), files.end(), [](const File& file) { return file.stem == L"fr"; });
    if (reference == files.end()) fail(L"locales\\fr.po is missing");
    else
        for (const CatalogEntry& entry : reference->catalog.entries) french.emplace(entry.english, entry.translated);

    std::set<std::wstring> used, installer;
    const std::set<std::wstring> brands = {L"Maximus Audio", L"MAXIMUS AUDIO"};
    const auto require = [&](const std::wstring& text, const std::wstring& where) {
        const auto found = french.find(text);
        if (found == french.end() || found->second.empty()) fail(L"text without translation (" + where + L"): " + text);
    };
    const auto addStudioText = [&](const std::wstring& text, const std::wstring& where) {
        // Segoe Fluent Icons glyphs (private use area) are not text.
        const bool glyphs = std::all_of(text.begin(), text.end(), [](wchar_t c) { return c >= 0xE000 && c <= 0xF8FF; });
        if (text.empty() || glyphs || brands.count(text)) return;
        used.insert(text);
        require(text, where);
    };
    static const std::wregex call(LR"(\b(?:Tr|TrFormat|TrNoop)\(\s*L"((?:[^"\\]|\\.)*)\")");
    size_t calls = 0;
    for (const auto& file : std::filesystem::directory_iterator(source / L"src" / L"studio")) {
        if (file.path().extension() != L".cpp" && file.path().extension() != L".h") continue;
        const std::wstring text = ReadUtf8(file.path());
        for (std::wsregex_iterator it(text.begin(), text.end(), call), end; it != end; ++it) {
            std::wstring literal;
            if (!Unescape((*it)[1].str(), literal)) fail(L"unsupported escape: " + (*it)[1].str());
            else addStudioText(literal, file.path().filename().wstring());
            ++calls;
        }
    }
    const std::wstring rc = ReadUtf8(source / L"resources" / L"MaximusAudio.rc");
    const size_t begin = rc.find(L"#ifdef MAXIMUS_STUDIO_RESOURCE"), finish = rc.find(L"#endif", begin);
    static const std::wregex control(
        LR"re((?:^|\n)\s*(?:CAPTION|GROUPBOX|LTEXT|CTEXT|RTEXT|PUSHBUTTON|DEFPUSHBUTTON|AUTOCHECKBOX|AUTORADIOBUTTON|CONTROL)\s+"([^"]*)")re");
    size_t dialogTexts = 0;
    if (begin == std::wstring::npos || finish == std::wstring::npos) fail(L"dialogs not found in MaximusAudio.rc");
    else {
        const std::wstring dialogs = rc.substr(begin, finish - begin);
        for (std::wsregex_iterator it(dialogs.begin(), dialogs.end(), control), end; it != end; ++it, ++dialogTexts)
            addStudioText((*it)[1].str(), L"MaximusAudio.rc");
    }
    if (calls < 100 || dialogTexts < 50) fail(L"source analysis incomplete");

    // The installer's texts are the literals given to Get-Text.
    static const std::wregex installerCall(LR"re(\bGet-Text\s+(?:'((?:[^']|'')*)'|"((?:[^"`]|`.)*)"))re");
    size_t installerCalls = 0;
    for (const auto& file : std::filesystem::directory_iterator(source / L"scripts")) {
        if (file.path().extension() != L".ps1") continue;
        const std::wstring text = ReadUtf8(file.path());
        for (std::wsregex_iterator it(text.begin(), text.end(), installerCall), end; it != end; ++it, ++installerCalls) {
            const bool doubleQuoted = (*it)[2].matched;
            std::wstring literal;
            if (!UnescapePowerShell((*it)[doubleQuoted ? 2 : 1].str(), doubleQuoted, literal)) {
                fail(L"installer text that is not a plain literal: " + (*it)[0].str());
                continue;
            }
            installer.insert(literal);
            require(literal, file.path().filename().wstring());
        }
    }
    if (installerCalls < 100) fail(L"installer analysis incomplete");

    std::set<std::wstring> everything = used;
    everything.insert(installer.begin(), installer.end());
    const auto ascii = [](const std::wstring& text) {
        return std::all_of(text.begin(), text.end(), [](wchar_t c) { return c < 0x80; });
    };
    size_t entries = 0;
    for (const File& file : files) {
        const std::wstring name = file.stem + L".po";
        std::set<std::wstring> seen;
        size_t translated = 0;
        for (const CatalogEntry& entry : file.catalog.entries) {
            ++entries;
            if (!seen.insert(entry.english).second) fail(name + L": duplicate entry: " + entry.english);
            if (!everything.count(entry.english)) fail(name + L": unused entry: " + entry.english);
            if (entry.translated.empty()) continue;
            ++translated;
            if (FormatSpecifiers(entry.english) != FormatSpecifiers(entry.translated))
                fail(name + L": different format fields: " + entry.english);
            // The installer writes its errors through the OEM code page of the console.
            if (installer.count(entry.english) && !ascii(entry.translated))
                fail(name + L": installer text with non-ASCII characters: " + entry.english);
        }
        if (translated * 2 < everything.size()) fail(name + L": less than half of the texts are translated");
    }

    // Effect pack: driver\MaximusAudioEffects.inx is the single source of the INF files (one per ";@ <file>" line). Windows
    // reads only one section per installation, [Strings] or [Strings.000c]; the displayed name stays Maximus Audio Effects.
    std::map<std::wstring, std::wstring> infs;
    {
        std::wistringstream lines(ReadUtf8(source / L"driver" / L"MaximusAudioEffects.inx"));
        std::wstring line, current;
        while (std::getline(lines, line)) {
            if (line.rfind(L";@ ", 0) == 0) {
                current = line.substr(3);
                if (!current.empty() && current.back() == L'\r') current.pop_back();
                infs[current];
            } else if (!current.empty()) {
                (infs[current] += line) += L'\n';
            }
        }
    }
    if (infs.size() != 2 || !infs.count(L"MaximusAudioEffects.inf") || !infs.count(L"MaximusAudioEffectsExtension.inf"))
        fail(L"effect pack INF files not found in driver\\MaximusAudioEffects.inx");
    for (const auto& [name, content] : infs) {
        std::map<std::wstring, std::map<std::wstring, std::wstring>> sections;
        std::wistringstream lines(content);
        std::wstring line, section;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            if (line.size() > 2 && line.front() == L'[' && line.back() == L']') section = line.substr(1, line.size() - 2);
            else if (const size_t equal = line.find(L'='); (section == L"Strings" || section == L"Strings.000c") &&
                                                            equal != std::wstring::npos && line.front() != L';')
                sections[section][line.substr(0, equal)] = line.substr(equal + 1);
        }
        const auto& base = sections[L"Strings"];
        const auto& local = sections[L"Strings.000c"];
        bool same = base.size() > 1 && base.size() == local.size();
        for (const auto& [key, value] : base) {
            const auto other = local.find(key);
            same = same && other != local.end() && (value.find(L'{') == std::wstring::npos || other->second == value);
        }
        if (!same) fail(L"[Strings] and [Strings.000c] sections differ: " + name);
        for (const wchar_t* key : {L"Component", L"Extension"})
            for (const auto* strings : {&base, &local})
                if (const auto it = strings->find(key); it != strings->end() && it->second != L"\"Maximus Audio Effects\"")
                    fail(L"pack name differs from Maximus Audio Effects: " + name + L" " + key);
    }

    // Embedded catalogs against the files: a stale Locales.rc or another sort order shows here.
    if (LanguageChoiceCount() != 2 + std::min<size_t>(files.size(), kMaxLanguageChoices - 2))
        fail(L"the language list does not match locales\\*.po");
    else {
        if (!LanguageChoiceTag(0).empty() || LanguageChoiceTag(1) != L"en" || wcscmp(LanguageLabel(1), L"English"))
            fail(L"Automatic and English choices");
        for (size_t i = 0; i < files.size(); ++i) {
            const Catalog& catalog = files[i].catalog;
            const DWORD choice = static_cast<DWORD>(i) + 2;
            if (LanguageChoiceTag(choice) != catalog.tag || catalog.name != LanguageLabel(choice))
                fail(catalog.tag + L": language choice differs from the file");
            SetUiLanguage(catalog.tag);
            if (CurrentUiLanguage() != catalog.tag) fail(catalog.tag + L": catalog not selected");
            std::set<std::wstring> checked;
            for (const CatalogEntry& entry : catalog.entries)
                if (!entry.translated.empty() && checked.insert(entry.english).second &&
                    Tr(entry.english.c_str()) != entry.translated)
                    fail(catalog.tag + L": embedded catalog differs from the file: " + entry.english);
        }
    }
    for (const File& file : files) {
        const std::wstring& tag = file.catalog.tag;
        const std::wstring primary = tag.substr(0, tag.find(L'-'));
        if (MatchUiLanguage(tag) != tag || MatchUiLanguage(ToLower(tag)) != tag ||
            MatchUiLanguage(primary + L"-ZZ").rfind(primary, 0) != 0 || MatchUiLanguage(primary + L"_ZZ").rfind(primary, 0) != 0)
            fail(tag + L": language matching");
    }
    for (const wchar_t* tag : {L"", L"f", L"-", L"zz-ZZ"})
        if (!MatchUiLanguage(tag).empty()) fail(std::wstring(L"a catalog matches ") + tag);
    if (reference != files.end())
        for (const wchar_t* tag : {L"fr-CA", L"FR-fr", L"fr_BE"})
            if (MatchUiLanguage(tag) != L"fr") fail(std::wstring(L"French not matched for ") + tag);
    const auto hasCatalog = [&](std::wstring_view stem) {
        return std::any_of(files.begin(), files.end(), [&](const File& file) { return file.stem == stem; });
    };
    // Chinese follows the script: Traditional for Taiwan, Hong Kong, Macau and zh-Hant, Simplified otherwise.
    if (hasCatalog(L"zh-CN") && hasCatalog(L"zh-TW")) {
        const struct {
            const wchar_t* windows;
            const wchar_t* expected;
        } chinese[] = {{L"zh-HK", L"zh-TW"}, {L"zh-MO", L"zh-TW"},    {L"zh-Hant", L"zh-TW"}, {L"zh_Hant_HK", L"zh-TW"},
                       {L"zh-SG", L"zh-CN"}, {L"zh-Hans", L"zh-CN"}, {L"zh-Hans-HK", L"zh-CN"}, {L"zh", L"zh-CN"}};
        for (const auto& item : chinese)
            if (MatchUiLanguage(item.windows) != item.expected) fail(std::wstring(L"Chinese not matched for ") + item.windows);
    }
    if (const std::wstring windows = WindowsUiLanguage(); windows != L"en" && MatchUiLanguage(windows) != windows)
        fail(L"the Windows language does not name a catalog");

    SetUiLanguage(L"en");
    if (CurrentUiLanguage() != L"en" || UiLocaleName() != L"en-US" || wcscmp(Tr(L"Default"), L"Default") ||
        TrFormat(L"%d-%ls", 7, L"x") != L"7-x" || CompositionDisplayName(kDefaultComposition) != L"Default" ||
        CompositionName(L"DEFAULT") != kDefaultComposition || CompositionName(kDefaultComposition) != kDefaultComposition ||
        CompositionName(L"Rock") != L"Rock")
        fail(L"English texts");
    // The page is a child window (DS_CONTROL | WS_CHILD): it needs a parent.
    HWND parent = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    HWND page = parent ? CreateDialogParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_EFFECTS), parent, PlainDialog, 0)
                       : nullptr;
    wchar_t label[64]{};
    if (!page) fail(L"creating the Effects page");
    else {
        TranslateDialog(page);
        GetDlgItemTextW(page, IDC_NEUTRAL, label, ARRAYSIZE(label));
        if (wcscmp(label, L"Reset effects")) fail(L"English dialog");
    }
    SetUiLanguage(L"fr");
    if (CurrentUiLanguage() != L"fr" || wcscmp(Tr(L"Default"), kDefaultComposition) ||
        CompositionDisplayName(kDefaultComposition) != kDefaultComposition || CompositionName(L"par défaut") != kDefaultComposition ||
        wcscmp(Tr(L"Text missing from the catalog"), L"Text missing from the catalog"))
        fail(L"French texts");
    if (page) {
        TranslateDialog(page);
        GetDlgItemTextW(page, IDC_NEUTRAL, label, ARRAYSIZE(label));
        if (wcscmp(label, L"Effets neutres")) fail(L"dialog translated to French");
        DestroyWindow(page);
    }
    if (parent) DestroyWindow(parent);
    SetUiLanguage(L"en");
    std::printf("[%s Language] %zu catalogs (%zu entries), %zu Tr calls, %zu dialog texts, %zu installer texts and the effect pack "
                "INF files verified.\n",
                failures ? "FAIL" : "OK", files.size(), entries, calls, dialogTexts, installerCalls);
    return failures ? 1 : 0;
}

// Needs no sound card: everything runs on synthesized signals.
int RunAnalysis() {
    using namespace maximus_studio::audio;
    int failures = 0;
    const auto check = [&](bool ok, const char* step) {
        if (!ok) {
            ++failures;
            Fail(step);
        }
    };
    const auto sine = [](auto& block, double hz, double amplitude) {
        for (size_t i = 0; i < block.size(); ++i)
            block[i] = static_cast<float>(amplitude * std::sin(2 * 3.141592653589793 * hz * static_cast<double>(i) / 48000.0));
    };

    WAVEFORMATEX pcm{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    check(KindOf(pcm) == SampleKind::Int16, "16-bit PCM format");
    pcm.wBitsPerSample = 24;
    check(KindOf(pcm) == SampleKind::Int24, "24-bit PCM format");
    pcm.wBitsPerSample = 8;
    check(KindOf(pcm) == SampleKind::Unknown, "8-bit PCM format rejected");
    WAVEFORMATEXTENSIBLE extensible{};
    extensible.Format = {WAVE_FORMAT_EXTENSIBLE, 2, 48000, 384000, 8, 32, sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)};
    extensible.SubFormat = {WAVE_FORMAT_IEEE_FLOAT, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
    check(KindOf(extensible.Format) == SampleKind::Float32, "32-bit float extensible format");
    extensible.SubFormat.Data1 = 0x0092; // AC-3 over S/PDIF: compressed stream
    check(KindOf(extensible.Format) == SampleKind::Unknown, "unknown extensible subformat rejected");

    const BYTE int16[] = {0x00, 0x80}, int24[] = {0x00, 0x00, 0x40, 0x00, 0x00, 0xC0};
    const float floats[] = {-0.25f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()};
    const auto* raw = reinterpret_cast<const BYTE*>(floats);
    check(ReadSample(int16, SampleKind::Int16) == -1.0f && ReadSample(int24, SampleKind::Int24) == 0.5f &&
          ReadSample(int24 + 3, SampleKind::Int24) == -0.5f && ReadSample(raw, SampleKind::Float32) == -0.25f &&
          ReadSample(raw + 4, SampleKind::Float32) == 0.0f && ReadSample(raw + 8, SampleKind::Float32) == 0.0f,
          "sample decoding (NaN and infinity mapped to 0)");

    // Full-scale 1 kHz sine: 0 dB in band 4 (1037 Hz) of the 8 bands, curve peak at the point nearest 1 kHz;
    // silence and bands above Nyquist read 0; a sample rate that is too low is rejected.
    auto meter = std::make_unique<BandMeter>();
    auto block = std::make_unique<Block<kEqFftSize>>();
    sine(*block, 1000.0, 1.0);
    float levels[8]{}, points[61]{};
    SpectrumCurve curve{.points = 61, .levels = points};
    const bool measured = meter->Measure(*block, 48000, 8, levels, &curve);
    bool alone = levels[4] > 0.95f;
    for (int b = 0; b < 8; ++b) alone = alone && (b == 4 || levels[b] < 0.5f);
    const long peak = std::lround((curve.points - 1) * std::log(1000.0 / curve.lowHz) / std::log(curve.highHz / curve.lowHz));
    check(measured && alone, "1 kHz sine in its equalizer band");
    check(std::max_element(std::begin(points), std::end(points)) - std::begin(points) == peak, "curve peak at 1 kHz");
    check(!meter->Measure(*block, 7999, 8, levels, nullptr), "sample rate too low rejected");
    check(meter->Measure(*block, 8000, 8, levels, nullptr) && levels[6] == 0.0f && levels[7] == 0.0f, "bands above Nyquist");
    block->fill(0.0f);
    check(meter->Measure(*block, 48000, 8, levels, nullptr) &&
          std::all_of(std::begin(levels), std::end(levels), [](float v) { return v == 0.0f; }), "silence");

    const auto loudest = [&](double hz) {
        auto analyzer = std::make_unique<Analyzer>();
        auto samples = std::make_unique<Samples>();
        sine(*samples, hz, 0.05);
        for (int frame = 0; frame < 30; ++frame) analyzer->Update(*samples, 48000, 0.016f);
        return std::max_element(analyzer->level.begin(), analyzer->level.end()) - analyzer->level.begin();
    };
    const auto low = loudest(250.0), middle = loudest(1000.0), high = loudest(4000.0);
    check(0 < low && low < middle && middle < high && high < kBands - 1, "visualizer spectrum from bass to treble");

    std::printf("[%s Analysis] Sample formats, equalizer bands and visualizer spectrum verified.\n",
                failures ? "FAIL" : "OK");
    return failures ? 1 : 0;
}

// A synthetic redirect to the local test server, with no DNS or third-party service.
bool RedirectedMedia(const std::wstring& finalUrl, const std::string& expected) {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) return false;
    const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int size = sizeof(local);
    bool ok = false;
    if (listener != INVALID_SOCKET && bind(listener, reinterpret_cast<sockaddr*>(&local), size) == 0 &&
        getsockname(listener, reinterpret_cast<sockaddr*>(&local), &size) == 0 && listen(listener, 1) == 0) {
        std::jthread reply([&] {
            fd_set ready{};
            FD_SET(listener, &ready);
            timeval timeout{3, 0};
            if (select(0, &ready, nullptr, nullptr, &timeout) != 1) return;
            const SOCKET client = accept(listener, nullptr, nullptr);
            if (client == INVALID_SOCKET) return;
            const DWORD ms = 2000;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
            char request[2048]{};
            if (recv(client, request, sizeof(request), 0) > 0) {
                const std::string redirect = "HTTP/1.1 302 Found\r\nConnection: close\r\nContent-Length: 0\r\nLocation: " +
                                             net::WideToUtf8(finalUrl) + "\r\n\r\n";
                send(client, redirect.data(), static_cast<int>(redirect.size()), 0);
            }
            closesocket(client);
        });
        const auto address = L"http://127.0.0.1:" + std::to_wstring(ntohs(local.sin_port)) + L"/old/list";
        net::HttpResult result;
        ok = SUCCEEDED(net::HttpSend({.url = address, .direct = true, .mediaRead = net::HttpRequest::MediaRead::Playlist}, result)) &&
             result.status == 200 && result.body == expected &&
             media::ResolveLink(result.finalUrl, L"channel") == media::ResolveLink(finalUrl, L"channel");
    }
    if (listener != INVALID_SOCKET) closesocket(listener);
    WSACleanup();
    return ok;
}

int RunMedia() {
    int failures = 0;
    const auto check = [&](bool ok, const char* step) {
        if (!ok) {
            ++failures;
            Fail(step);
        }
    };
    const auto json = [](std::string_view text) {
        net::JsonValue value;
        if (!net::ParseJson(text, value)) value.kind = net::JsonValue::Kind::Null;
        return value;
    };

    // Lyrics: headers ignored, multiple timestamps, [offset:+500] (lyrics 0.5 s earlier), per-word timing stripped.
    const auto lrc = lyrics::Parse(L"[ar:Artiste]\r\n[offset:+500]\r\n[00:12.34][01:02.5]Refrain <00:12.50>mot\r\n[00:05]Intro\n[00:20.123]Fin\n");
    check(lrc.synced && lrc.lines.size() == 4 && lrc.lines[0].ms == 4500 && lrc.lines[0].text == L"Intro" &&
          lrc.lines[1].ms == 11840 && lrc.lines[1].text == L"Refrain mot" && lrc.lines[2].ms == 19623 &&
          lrc.lines[3].ms == 62000 && lrc.lines[3].text == L"Refrain mot", "LRC lyrics sorted and offset");
    check(lyrics::LineAt(lrc, 4499) == -1 && lyrics::LineAt(lrc, 4500) == 0 && lyrics::LineAt(lrc, 15000) == 1 &&
          lyrics::LineAt(lrc, 100000) == 3, "current line of synced lyrics");
    check(lyrics::Parse(L"[00:01:50]a").lines.at(0).ms == 1500 && lyrics::Parse(L"[00:01.5]a").lines.at(0).ms == 1500,
          "[mm:ss:xx] and [mm:ss.x] timestamps");
    const auto invalid = lyrics::Parse(L"[00:61]x");
    check(!invalid.synced && invalid.lines.size() == 1 && invalid.lines[0].text == L"[00:61]x", "invalid timestamp kept as text");
    const auto plain = lyrics::Parse(L"\n\nCouplet 1\n\n\nCouplet 2\n\n");
    check(!plain.synced && plain.lines.size() == 3 && plain.lines[0].text == L"Couplet 1" && plain.lines[1].text.empty() &&
          plain.lines[2].text == L"Couplet 2" && lyrics::LineAt(plain, 1000) == -1, "unsynced lyrics");

    karaoke::CaptionView caption;
    check(!karaoke::CaptionAt(lrc, -1000, caption) && !karaoke::CaptionAt(plain, 1000, caption) && !karaoke::CaptionAt({}, 0, caption),
          "no caption more than 5 s before the first line, nor without synced lyrics");
    check(karaoke::CaptionAt(lrc, 0, caption) && caption.current == L"\u266A" && caption.next == L"Intro" && caption.previous.empty() &&
          caption.ageMs == -1 && caption.lineMs == 4500, "caption of the intro");
    check(karaoke::CaptionAt(lrc, 4500, caption) && caption.previous.empty() && caption.current == L"Intro" && caption.next == L"Refrain mot" &&
          caption.ageMs == 0 && caption.lineMs == 7340, "caption of the first line");
    check(karaoke::CaptionAt(lrc, 15000, caption) && caption.previous == L"Intro" && caption.current == L"Refrain mot" &&
          caption.next == L"Fin" && caption.ageMs == 3160 && caption.lineMs == 7783, "caption of a line in the middle");
    check(karaoke::CaptionAt(lrc, 62500, caption) && caption.previous == L"Fin" && caption.current == L"Refrain mot" && caption.next.empty() &&
          caption.ageMs == 500 && caption.lineMs == 0 && karaoke::CaptionAt(lrc, 72000, caption) && !karaoke::CaptionAt(lrc, 72001, caption),
          "caption of the last line, which goes 10 s after its start");
    const auto gaps = lyrics::Parse(L"[00:01.00]Un\n[00:03.00]\n[00:06.00]Deux\n");
    check(karaoke::CaptionAt(gaps, 4000, caption) && caption.previous == L"Un" && caption.current == L"\u266A" && caption.next == L"Deux",
          "a blank line of synced lyrics shows a note");

    const auto clean = [](const wchar_t* artist, const wchar_t* title) { return lyrics::Clean({artist, title, L"", 0}); };
    const auto video = clean(L"", L"Daft Punk - Get Lucky (Official Video)");
    check(video.artist == L"Daft Punk" && video.title == L"Get Lucky", "\"Artist - Title (Official Video)\"");
    const auto remaster = lyrics::Clean({L"Queen", L"Bohemian Rhapsody - Remastered 2011", L"", 355});
    check(remaster.artist == L"Queen" && remaster.title == L"Bohemian Rhapsody" && remaster.seconds == 355, "\"Title - Remastered 2011\"");
    check(clean(L"Daft Punk - Topic", L"Get Lucky").artist == L"Daft Punk", "\"- Topic\" channel");
    const auto vevo = clean(L"AdeleVEVO", L"Adele - Hello");
    check(vevo.artist == L"Adele" && vevo.title == L"Hello", "VEVO channel and repeated artist");
    check(clean(L"", L"Get Lucky feat. Pharrell Williams | Live").title == L"Get Lucky", "guest and \"|\" removed");
    check(clean(L"Zaz", L"\"Je veux\"").title == L"Je veux" && clean(L"Zaz", L"\u00AB Je veux \u00BB").title == L"Je veux",
          "quotes removed");
    check(lyrics::SameSong({L"Beyonc\u00E9", L"Halo"}, {L"BEYONCE", L"halo!"}) && !lyrics::SameSong({L"A", L"Halo"}, {L"A", L"Hello"}),
          "comparison ignoring accents, case and punctuation");

    check(lyrics::GetUrl({L"AC/DC", L"Back In Black", L"Back in Black", 255}) ==
              L"https://lrclib.net/api/get?artist_name=AC%2FDC&track_name=Back%20In%20Black&album_name=Back%20in%20Black&duration=255" &&
          lyrics::GetUrl({L"Zaz", L"Je veux", L"", 0}) == L"https://lrclib.net/api/get?artist_name=Zaz&track_name=Je%20veux",
          "LRCLIB /api/get request");
    check(lyrics::SearchUrl({L"Zaz", L"Je veux"}, true) == L"https://lrclib.net/api/search?q=Zaz%20Je%20veux" &&
          lyrics::SearchUrl({L"", L"Je veux"}, false) == L"https://lrclib.net/api/search?track_name=Je%20veux",
          "LRCLIB /api/search request");
    check(net::UrlEncode(L"\u00E9 \u00E0~") == L"%C3%A9%20%C3%A0~", "UTF-8 encoding of requests");

    lyrics::Lyrics found;
    check(lyrics::FromRecord(json(R"({"syncedLyrics":"[00:01.00]Un\n[00:02.00]Deux","plainLyrics":"Un\nDeux","instrumental":false})"), found) &&
          found.synced && found.lines.size() == 2 && found.lines[1].ms == 2000, "synced lyrics preferred");
    check(lyrics::FromRecord(json(R"({"syncedLyrics":null,"plainLyrics":"Un\nDeux"})"), found) && !found.synced &&
          found.lines.size() == 2 && found.lines[0].ms == -1, "plain lyrics as a fallback");
    check(lyrics::FromRecord(json(R"({"instrumental":true})"), found) && found.instrumental && found.lines.empty() &&
          !lyrics::FromRecord(json("{}"), found), "instrumental track, empty record");
    const auto results = json(R"([
        {"trackName":"Halo","artistName":"Other","duration":200,"syncedLyrics":"[00:01.00]x"},
        {"trackName":"Hello","artistName":"Beyonc\u00e9","duration":261,"syncedLyrics":"[00:01.00]x"},
        {"trackName":"Halo","artistName":"Beyonce","duration":262,"plainLyrics":"x"},
        {"trackName":"Halo","artistName":"Beyonc\u00e9","duration":261,"syncedLyrics":"[00:01.00]x"},
        {"trackName":"Halo","artistName":"Beyonc\u00e9","duration":261}])");
    check(lyrics::Choose(results, {L"Beyonc\u00E9", L"Halo", L"", 261}) == 3 && lyrics::Choose(results, {L"X", L"Inconnu", L"", 0}) == -1 &&
          lyrics::Choose(json(R"j([{"trackName":"Halo (Live)","artistName":"Other","plainLyrics":"x"}])j"), {L"Beyonc\u00E9", L"Halo", L"", 0}) == -1,
          "choice of the best LRCLIB result");
    check(lyrics::Choose(json(R"j([{"trackName":"Get Lucky","artistName":"Other One","syncedLyrics":"[00:01.00]x"},
                                   {"trackName":"Get Lucky","artistName":"Daft Punk","syncedLyrics":"[00:01.00]x"}])j"),
                         {L"", L"Daft Punk Get Lucky", L"", 0}) == 1 &&
          lyrics::Choose(json(R"j([{"trackName":"Get Lucky","artistName":"Daft Punk","syncedLyrics":"[00:01.00]x"}])j"),
                         {L"Get Lucky", L"Daft Punk", L"", 0}) == -1,
          "a query holding the artist and the title prefers the result of that artist; a swapped order is not guessed here");

    const auto icyTitle = [](std::string block) { return net::IcyTitle(block); };
    std::string padded = "StreamTitle='Hello';";
    padded.append(3, '\0');
    check(icyTitle("StreamTitle='Daft Punk - Get Lucky';StreamUrl='';") == L"Daft Punk - Get Lucky" &&
          icyTitle("StreamTitle='Guns N' Roses - Don't Cry';StreamUrl='';") == L"Guns N' Roses - Don't Cry" &&
          icyTitle("StreamTitle='Caf\xC3\xA9 del Mar';") == L"Caf\u00E9 del Mar" && icyTitle("StreamTitle='Caf\xE9 del Mar';") == L"Caf\u00E9 del Mar" &&
          icyTitle("StreamTitle=' A \t B\r\n C ';") == L"A B C" && icyTitle(padded) == L"Hello" && icyTitle("StreamTitle='Half'") == L"Half" &&
          icyTitle("StreamUrl='x';").empty() && icyTitle("StreamTitle='';").empty() && icyTitle({}).empty(),
          "titles announced by a radio: apostrophes, UTF-8 and Windows-1252, spaces, padding, missing title");
    std::string audio(8, 'a'), icyBlock;
    const bool waitsForLength = net::ReadIcyBlock(audio, 8, icyBlock) == net::IcyRead::NeedMore;
    audio += '\x02';
    audio += "StreamTitle='x';";
    const bool waitsForBlock = net::ReadIcyBlock(audio, 8, icyBlock) == net::IcyRead::NeedMore;
    audio.append(16, '\0');
    audio += "more audio";
    const bool readsBlock = net::ReadIcyBlock(audio, 8, icyBlock) == net::IcyRead::Complete && icyBlock == "StreamTitle='x';";
    const bool emptyBlock = net::ReadIcyBlock(std::string(8, 'a') + '\0', 8, icyBlock) == net::IcyRead::Complete && icyBlock.empty();
    check(waitsForLength && waitsForBlock && readsBlock && emptyBlock && net::ReadIcyBlock(audio, 0, icyBlock) == net::IcyRead::NeedMore,
          "radio metadata block: complete only with its whole length, zeros trimmed, empty block, no interval");

    using media::LinkKind;
    check(media::NormalizeLink(L"  \"www.exemple.com/radio\" ") == L"https://www.exemple.com/radio" &&
          media::NormalizeLink(L"<radio.exemple.fr:8000/live>") == L"http://radio.exemple.fr:8000/live" &&
          media::NormalizeLink(L"C:\\Musique\\a.mp3") == L"C:\\Musique\\a.mp3" && media::NormalizeLink(L"bonjour") == L"bonjour" &&
          media::NormalizeLink(L"exemple.com:abc") == L"exemple.com:abc", "normalized links");
    check(media::ClassifyLink(L"https://www.youtube.com/watch?v=abc") == LinkKind::WebPage &&
          media::ClassifyLink(L"https://m.youtube.com/watch?v=abc") == LinkKind::WebPage &&
          media::ClassifyLink(L"https://notyoutube.com/x") == LinkKind::Stream &&
          media::ClassifyLink(L"https://radio.exemple.com/liste.pls") == LinkKind::Playlist &&
          media::ClassifyLink(L"https://exemple.com/liste.xspf?x=1") == LinkKind::Playlist &&
          media::ClassifyLink(L"http://exemple.com/live.m3u8") == LinkKind::Playlist &&
          media::ClassifyLink(L"C:\\Listes\\a.m3u8") == LinkKind::Playlist &&
          media::ClassifyLink(L"C:\\Musique\\a.flac") == LinkKind::File &&
          media::ClassifyLink(L"file:///C:/Musique/a.mp3") == LinkKind::File &&
          media::ClassifyLink(L"rtsp://camera/flux") == LinkKind::Stream &&
          media::ClassifyLink(L"ftp://exemple.com/a.mp3") == LinkKind::Unsupported &&
          media::ClassifyLink(L"https:///x") == LinkKind::Unsupported && media::ClassifyLink(L"   ") == LinkKind::Empty,
          "link classification");
    check(media::LinkHost(L"http://Radio.Example.COM:8000/live") == L"radio.example.com" &&
          media::LinkTitle(L"https://h.example/Mes%20Chansons/Ma%20Chanson.mp3?x=1") == L"Ma Chanson" &&
          media::LinkTitle(L"https://h.example/") == L"h.example" && media::LinkTitle(L"C:\\Musique\\Titre.flac") == L"Titre",
          "host and title of a link");
    bool malformed = true;
    for (const wchar_t* bad : {L"https://:80/x", L"http://a..example/x", L"http://-a.example/x", L"https://h:65536/",
                               L"https://h:0/", L"https://h:/", L"https://h:abc/", L"https://h:80:81/", L"https://[bad]/",
                               L"https://[::1", L"https://[::1]other/", L"https://user:pw@h/", L"http://999.0.0.1/",
                               L"https://h\\other/x", L"https://h/a b", L"https://h/%zz", L"https://h/%0D%0A",
                               L"http://h/\nHost:x", L"https://h/<tag>"})
        malformed = malformed && !media::IsWebLink(bad) && media::ClassifyLink(bad) == LinkKind::Unsupported;
    check(malformed && media::IsWebLink(L"HTTPS://[2001:db8::1]:65535/A%20B?p=1#x") &&
          media::IsWebLink(L"http://127.0.0.1:8080/") && media::IsWebLink(L"https://Radio.Example./live"),
          "authorities, ports, spaces, control characters and IPv6");
    check(media::LocalPath(L"C:\\Ma musique\\a.mp3") == L"C:\\Ma musique\\a.mp3" &&
          media::LocalPath(L"\\\\serveur\\musique\\a.mp3") == L"\\\\serveur\\musique\\a.mp3" &&
          media::LocalPath(L"file:///C:/Ma%20musique/a.mp3") == L"C:\\Ma musique\\a.mp3" &&
          media::LocalPath(L"C:relatif").empty() && media::LocalPath(L"file://").empty() &&
          media::LocalPath(L"\\\\.\\pipe\\sortie").empty() && media::LocalPath(L"file:///C:/nom%00.mp3").empty(),
          "only explicit local paths are accepted");
    check(media::ResolveLink(L"https://h.example/a/b.pls", L"//cdn.example/s") == L"https://cdn.example/s" &&
          media::ResolveLink(L"https://h.example", L"s.mp3") == L"https://h.example/s.mp3" &&
          media::ResolveLink(L"https://h.example/a/b.pls?x=1", L"c.mp3") == L"https://h.example/a/c.mp3" &&
          media::ResolveLink(L"C:\\Listes\\l.m3u", L"\\Musique\\a.mp3") == L"C:\\Musique\\a.mp3" &&
          media::ResolveLink(L"C:\\Listes\\l.m3u", L"sous/a.mp3") == L"C:\\Listes\\sous\\a.mp3" &&
          media::ResolveLink(L"C:\\Listes\\l.m3u", L"http://x/y") == L"http://x/y", "relative links in playlists");
    check(media::ResolveLink(L"https://h.example/a/b/list?old", L"../../x/./z?y#t") == L"https://h.example/x/z?y#t" &&
          media::ResolveLink(L"https://h.example/a/list?old#t", L"?new") == L"https://h.example/a/list?new",
          "segment resolution and path kept for a relative query");
    const auto mixed = media::ParsePlaylist(L"#EXTM3U\nfile:///C:/local.mp3\nC:\\musique\\local.mp3\n\\\\serveur\\x\\a.mp3\n"
                                            L"file:local.mp3\nhttps://:99/flux\n//cdn.example:8080/live\n../radio.mp3\n",
                                            L"https://h.example/dir/list.m3u");
    check(mixed.rejected == 5 && mixed.entries.size() == 2 && mixed.entries[0].url == L"https://cdn.example:8080/live" &&
          mixed.entries[1].url == L"https://h.example/radio.mp3", "no local path from a remote playlist");

    const auto pls = media::ParsePlaylist(L"[playlist]\r\nFile2=http://b.example/stream\r\nTitle1=Un\r\nFile1=un.mp3\r\nTitle2=Deux\r\n"
                                          L"NumberOfEntries=2\r\n", L"https://radio.example/dir/liste.pls");
    check(pls.entries.size() == 2 && pls.entries[0].title == L"Un" && pls.entries[0].url == L"https://radio.example/dir/un.mp3" &&
          pls.entries[1].title == L"Deux" && pls.entries[1].url == L"http://b.example/stream", "PLS playlist");
    const auto asx = media::ParsePlaylist(L"<asx version=\"3.0\"><entry><title>Radio &amp; Co</title><ref href=\"http://a.example/1\"/>"
                                          L"<ref href = 'http://a.example/2' /></entry></asx>", L"");
    check(asx.entries.size() == 2 && asx.entries[0].title == L"Radio & Co" && asx.entries[0].url == L"http://a.example/1" &&
          asx.entries[1].url == L"http://a.example/2", "ASX playlist");
    const auto xspf = media::ParsePlaylist(L"<?xml version=\"1.0\"?><playlist version=\"1\" xmlns=\"http://xspf.org/ns/0/\"><trackList>"
                                           L"<track><location>http://x.example/a.ogg</location><title>A</title></track>"
                                           L"<track><location>b.ogg</location></track></trackList></playlist>", L"C:\\Listes\\l.xspf");
    check(xspf.entries.size() == 2 && xspf.entries[0].title == L"A" && xspf.entries[0].url == L"http://x.example/a.ogg" &&
          xspf.entries[1].url == L"C:\\Listes\\b.ogg", "XSPF playlist");
    const auto hls = media::ParsePlaylist(L"#EXTM3U\n#EXT-X-VERSION:3\n#EXTINF:10,\nseg1.ts\n", L"https://h.example/live.m3u8");
    check(hls.hls && hls.entries.empty(), "HLS playlist read as a stream");
    check(!media::ParsePlaylist(L"#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-KEY:METHOD=AES-128,URI=\"file:///C:/k\"\na.ts",
                                L"https://h.example/a.m3u8").hls &&
          !media::ParsePlaylist(L"#EXTM3U\n#EXT-X-VERSION:3", L"https://h.example/a.m3u8").hls &&
          media::ParsePlaylist(L"<html>\n/access\n</html>", L"https://h.example/list").entries.empty() &&
          media::ParsePlaylist(L"Unauthorized", L"https://h.example/list").entries.empty(),
          "HLS manifest without target or with a local key, and fake HTTP 200 responses rejected");
    const auto m3u = media::ParsePlaylist(L"#EXTM3U\r\n#EXTINF:123,Artiste - Titre\r\n/musique/a.mp3\r\n#EXTINF:-1,Radio\r\nhttp://r.example/live\r\n",
                                          L"https://h.example/x/l.m3u");
    check(!m3u.hls && m3u.entries.size() == 2 && m3u.entries[0].title == L"Artiste - Titre" &&
          m3u.entries[0].url == L"https://h.example/musique/a.mp3" && m3u.entries[1].title == L"Radio" &&
          m3u.entries[1].url == L"http://r.example/live", "M3U playlist");
    const auto iptvList = media::ParsePlaylist(
        L"#EXTM3U x-tvg-url=\"https://epg.example/guide.xml\"\r\n"
        L"#EXTINF:-1 tvg-name=\"Channel One\" tvg-logo=\"https://logo.example/one.png\" tvg-id=\"one.al\" tvg-country=\"AL\" group-title=\"Albania\",Channel One \u24C8\r\n"
        L"#EXTVLCOPT:http-user-agent=Mozilla\r\n"
        L"https://tv.example/one.m3u8\r\n"
        L"#EXTINF:-1 tvg-name=\"Named Only\" group-title=\"Albania\",\r\n"
        L"https://tv.example/two.m3u8\r\n"
        L"#EXTINF:-1 group-title=\"Albania\",No Extension\r\n"
        L"https://tv.example/live\r\n",
        L"https://h.example/playlist.m3u8");
    check(!iptvList.hls && iptvList.entries.size() == 3 && iptvList.entries[0].title == L"Channel One \u24C8" &&
          iptvList.entries[0].url == L"https://tv.example/one.m3u8" && iptvList.entries[0].group == L"Albania" &&
          iptvList.entries[0].logo == L"https://logo.example/one.png" && iptvList.entries[1].title == L"Named Only" &&
          iptvList.entries[2].url == L"https://tv.example/live", "IPTV list whose #EXTM3U header carries attributes");

    const auto countries = iptv::Countries();
    std::set<std::wstring> listFiles, regionCodes, countryNames;
    for (const auto& country : countries) {
        listFiles.insert(country.slug);
        regionCodes.insert(country.code);
        countryNames.insert(country.name);
    }
    check(countries.size() == 87 && listFiles.size() == 87 && regionCodes.size() == 87 && countryNames.size() == 87,
          "87 Free-TV countries, each with its own list file, region code and name");
    for (const auto& topic : iptv::Topics()) {
        check(listFiles.insert(topic.slug).second && countryNames.insert(topic.name).second &&
              media::ClassifyLink(iptv::ListUrl(topic.slug)) == media::LinkKind::Playlist,
              "TV topics have distinct names and playlist addresses, separate from country lists");
    }
    check(iptv::ListUrl({}) == L"https://raw.githubusercontent.com/Free-TV/IPTV/master/playlist.m3u8" &&
          iptv::ListUrl(L"hong_kong") == L"https://raw.githubusercontent.com/Free-TV/IPTV/master/playlists/playlist_hong_kong.m3u8",
          "addresses of the Free-TV lists");
    check(iptv::CountryByCode(L"fr") == iptv::FindCountry(L"france") && iptv::CountryByCode(L"GB") == iptv::FindCountry(L"uk") &&
          iptv::CountryByCode(L"xk") == iptv::FindCountry(L"kosovo") && !iptv::CountryByCode(L"ZZ") && !iptv::CountryByCode(L"") &&
          !iptv::FindCountry(L"atlantis") && !iptv::FindCountry(L""), "Free-TV countries found by region code or list name");
    const iptv::Channel plainChannel = iptv::Describe(L"Arte"), blocked = iptv::Describe(L"Arte \u24BC"),
                        several = iptv::Describe(L"Info \u24B9\u24BC \u24C8\u24B6"), inside = iptv::Describe(L"\u24B6 Info \u24C8 Plus"),
                        onlyMarker = iptv::Describe(L"\u24BC");
    check(plainChannel.name == L"Arte" && !plainChannel.sd && !plainChannel.geoBlocked && !plainChannel.youtube && !plainChannel.dailymotion &&
          blocked.name == L"Arte" && blocked.geoBlocked && !blocked.sd && several.name == L"Info" && several.sd && several.geoBlocked &&
          several.dailymotion && !several.youtube && iptv::Describe(L"News \u24CE").youtube && inside.name == L"\u24B6 Info \u24C8 Plus" &&
          !inside.sd && onlyMarker.name == L"\u24BC" && onlyMarker.geoBlocked && iptv::Describe(L"").name.empty(),
          "Free-TV markers at the end of a title: removed from the name and spelled out");

    const auto cacheFolder = std::filesystem::absolute(L"maximus-iptv-cache-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code gone;
    std::filesystem::remove_all(cacheFolder, gone);
    iptv::SetCacheDirectory(cacheFolder);
    std::string kept, everyCountry;
    const bool noCopy = !iptv::ReadCache(L"france", kept);
    const bool copiesWritten = iptv::WriteCache(L"france", "#EXTM3U\n#EXTINF:-1,A\nhttp://a/b\n") &&
                               iptv::WriteCache(L"france", "#EXTM3U\n#EXTINF:-1,B\nhttp://a/c\n") && iptv::WriteCache(L"", "all");
    const bool replaced = iptv::ReadCache(L"france", kept) && kept == "#EXTM3U\n#EXTINF:-1,B\nhttp://a/c\n";
    const bool everyCountryKept = iptv::ReadCache(L"", everyCountry) && everyCountry == "all" &&
                                  std::filesystem::exists(cacheFolder / L"all.m3u8") && !std::filesystem::exists(cacheFolder / L"france.m3u8.tmp");
    const bool refusedNames = !iptv::WriteCache(L"..\\evil", "x") && !iptv::WriteCache(L"France", "x") && !iptv::ReadCache(L"a/b", kept) &&
                              !iptv::WriteCache(L"italy", "") && !iptv::WriteCache(L"italy", std::string((16u << 20) + 1, 'x'));
    iptv::SetCacheDirectory({});
    std::filesystem::remove_all(cacheFolder, gone);
    check(noCopy && copiesWritten && replaced && everyCountryKept && refusedNames,
          "copies of the Free-TV lists: replaced as a whole, one file per list, names and size checked");

    // Update of a list: iptv-org annotations, sources, media signatures, HLS manifests, comparison keys.
    const iptv::Channel annotated = iptv::Describe(L"News 24 (1080p) [Not 24/7] [Geo-blocked]"), regional = iptv::Describe(L"Sky News (UK)"),
                        withMarker = iptv::Describe(L"Channel (720p) \u24CE"), bracketOnly = iptv::Describe(L"[Not 24/7]");
    check(annotated.name == L"News 24" && annotated.partTime && annotated.geoBlocked && !annotated.sd && regional.name == L"Sky News (UK)" &&
              !regional.partTime && withMarker.name == L"Channel" && withMarker.youtube && bracketOnly.name == L"[Not 24/7]" &&
              iptv::Describe(L"Info [Live]").name == L"Info [Live]",
          "iptv-org annotations: resolution, [Geo-blocked] and [Not 24/7] removed, other brackets kept");
    const auto ukSources = iptv::Sources(L"uk"), spanishNews = iptv::Sources(L"zz_news_es");
    check(ukSources.size() == 2 && ukSources[0].url == iptv::ListUrl(L"uk") && ukSources[0].dropGroup && !ukSources[0].optional &&
              ukSources[1].url == L"https://iptv-org.github.io/iptv/countries/uk.m3u" && ukSources[1].optional && !ukSources[1].dropGroup &&
              iptv::Sources(L"canada")[1].url == L"https://iptv-org.github.io/iptv/countries/ca.m3u" && spanishNews.size() == 2 &&
              spanishNews[1].url == L"https://iptv-org.github.io/iptv/languages/spa.m3u" && spanishNews[1].category == L"News" &&
              iptv::Sources(L"zz_vod_it").size() == 1 && iptv::Sources({}).size() == 1 && iptv::Sources({})[0].url == iptv::ListUrl({}),
          "update sources: Free-TV first, then iptv-org by country code (United Kingdom: uk) or by language and category");
    const std::string ts = FakeTransportStream();
    check(iptv::IsMediaSample(ts) && iptv::IsMediaSample("\x12\x34" + ts) && iptv::IsMediaSample(std::string("ID3\x04\0\0\0\0\0\x21", 10)) &&
              iptv::IsMediaSample(std::string("\0\0\0\x20" "ftypisom", 12)) && iptv::IsMediaSample("\xFF\xF1\x50\x80\x02\x1F\xFC") &&
              iptv::IsMediaSample(std::string("OggS\0\x02", 6)) && !iptv::IsMediaSample("<!DOCTYPE html><html>") &&
              !iptv::IsMediaSample("#EXTM3U\n#EXTINF:-1,x\n") && !iptv::IsMediaSample("{\"error\":404}") && !iptv::IsMediaSample("\x47"),
          "media signatures: MPEG-TS (also mid-packet), ID3, MP4, ADTS, Ogg; not text");
    iptv::Manifest master, segments, protectedStream, plainList;
    check(iptv::ReadManifest(L"\uFEFF#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1\r\nlow/index.m3u8\n#EXT-X-STREAM-INF:BANDWIDTH=2\nhttps://cdn.example/high.m3u8\n",
                             L"https://tv.example/live/master.m3u8", master) &&
              !master.media && master.links.size() == 2 && master.links[0] == L"https://tv.example/live/low/index.m3u8" &&
              iptv::ReadManifest(L"#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXT-X-KEY:METHOD=AES-128,URI=\"k.bin\",IV=0x1\n#EXTINF:6,\n/s/1.ts\n",
                                 L"https://tv.example/live/a.m3u8", segments) &&
              segments.media && segments.encrypted && !segments.drm && segments.links == std::vector<std::wstring>{L"https://tv.example/s/1.ts"} &&
              iptv::ReadManifest(L"#EXTM3U\n#EXT-X-SESSION-KEY:METHOD=AES-128,KEYFORMAT=\"urn:uuid:edef8ba9-79d6-4ace-a3c8-27dcd51d21ed\"\nv.m3u8\n",
                                 L"https://tv.example/m.m3u8", protectedStream) && protectedStream.drm &&
              iptv::ReadManifest(L"#EXTM3U\n#EXT-X-KEY:METHOD=NONE\n#EXTINF:-1,A\nhttps://tv.example/a\n", L"https://tv.example/l.m3u", plainList) &&
              !plainList.encrypted && !plainList.drm && !plainList.media && !iptv::ReadManifest(L"<html>", L"https://tv.example/", plainList),
          "HLS manifests: variants resolved, AES-128 segments, a DRM key system, no key; anything else is not a manifest");
    check(iptv::ChannelKey(L"One (720p) [Geo-blocked]") == iptv::ChannelKey(L"ONE HD") && iptv::ChannelKey(L"One \u24BC") == L"one" &&
              iptv::ChannelKey(L"France 24 (English)") != iptv::ChannelKey(L"France 24 (French)") && iptv::ChannelKey(L"Télé-Québec") == L"téléquébec" &&
    iptv::ChannelKey(L"Télé-Québec") == iptv::ChannelKey(L"Te\u0301le\u0301-Que\u0301bec") &&
              iptv::ChannelKey(L"HD").empty() && iptv::LinkKey(L"HTTP://TV.Example/a/b.m3u8?X=1") == iptv::LinkKey(L"https://tv.example/a/b.m3u8?X=1") &&
              iptv::LinkKey(L"https://tv.example/a/") == iptv::LinkKey(L"https://tv.example/a") &&
              iptv::LinkKey(L"https://tv.example/A") != iptv::LinkKey(L"https://tv.example/a"),
          "duplicates: names without markers, quality or punctuation; links over http or https, host in any case");
    check(iptv::CheckedName(L"https://lists.example/tv.m3u") == iptv::CheckedName(L"https://lists.example/tv.m3u") &&
              iptv::CheckedName(L"https://lists.example/tv.m3u") != iptv::CheckedName(L"https://lists.example/tv.m3u8") &&
              iptv::CheckedName(L"C:\\Lists\\tv.m3u").size() == 19 && iptv::CheckedName(L"").starts_with(L"user_"),
          "the copy of an updated list of the user is named after its address, in letters");
    {
        const FakeWebScope web;
        iptv::UpdateProgress progress;
        const iptv::UpdateResult country = iptv::Update(iptv::Sources(L"japan"), false, progress);
        std::vector<std::wstring> names, groups;
        for (const auto& channel : country.channels) {
            names.push_back(channel.title);
            groups.push_back(channel.group);
        }
        check(country.sources == 2 && country.tested == 10 && country.dead == 4 && country.duplicates == 2 && !country.cancelled &&
                  names == std::vector<std::wstring>{L"One \u24BC", L"Two \u24CE", L"Four (1080p) [Not 24/7]", L"Eight"} &&
                  groups == std::vector<std::wstring>{L"", L"", L"Movies", L"Kids"} && progress.done == 10 && progress.total == 10,
              "country update: Free-TV then iptv-org, same link and same name once, dead links, DRM and web pages dropped");
        iptv::UpdateProgress topicProgress;
        const iptv::UpdateResult topic = iptv::Update(iptv::Sources(L"zz_music_en"), false, topicProgress);
        check(topic.sources == 2 && topic.tested == 3 && topic.dead == 0 && topic.duplicates == 1 && topic.channels.size() == 2 &&
                  topic.channels[1].title == L"Hits (1080p)" && topic.channels[1].group == L"Music",
              "topic update: only the iptv-org channels of the topic's category");
        iptv::UpdateProgress fallbackProgress;
        const iptv::UpdateResult fallback =
            iptv::Update({iptv::Source{.url = L"https://lists.invalid/fallback.m3u"}}, true, fallbackProgress);
        check(fallback.sources == 1 && fallback.tested == 5 && fallback.dead == 1 && fallback.channels.size() == 3 &&
                  fallback.channels[0].title == L"Fallback channel" && fallback.channels[1].title == L"HLS fallback" &&
                  iptv::ChannelKey(fallback.channels[2].title) == L"téléquébec" && fallback.duplicates == 1,
              "IPTV update keeps the working HTTPS alternative, tries the next HLS variant, and deduplicates NFC-equivalent names and groups");
        iptv::UpdateProgress everywhere;
        const iptv::UpdateResult all = iptv::Update(iptv::Sources({}), true, everywhere);
        fakeWeb.down = true;
        iptv::UpdateProgress offline;
        const iptv::UpdateResult none = iptv::Update(iptv::Sources(L"japan"), false, offline);
        fakeWeb.down = false;
        iptv::UpdateProgress stopped;
        stopped.cancel = true;
        const iptv::UpdateResult cancelled = iptv::Update(iptv::Sources(L"japan"), false, stopped);
        check(all.sources == 1 && all.channels.size() == 2 && all.channels[0].group == L"Testland" && all.dead == 1 && !none.sources &&
                  none.error == kCannotConnect && none.channels.empty() && cancelled.cancelled && cancelled.channels.empty(),
              "update of every country (Free-TV only, groups kept), offline, cancelled");
    }

    check(media::StationsPath(L"tag", L"rock", L"", 50) ==
              L"/json/stations/search?tag=rock&order=clickcount&reverse=true&hidebroken=true&limit=50" &&
          media::StationsPath(L"state", L"Quebec", L"Radio X", 60).starts_with(L"/json/stations/search?state=Quebec&name=Radio%20X&") &&
          media::StationsPath(L"tag", L"classic rock", L"", 60).starts_with(L"/json/stations/search?tag=classic%20rock&") &&
          media::StationsPath(L"", L"", L"France Inter", 9999) ==
              L"/json/stations/search?name=France%20Inter&order=clickcount&reverse=true&hidebroken=true&limit=500" &&
          media::StationsPath(L"language", L"french", L"", 0).ends_with(L"?language=french&order=clickcount&reverse=true&hidebroken=true&limit=1"),
          "radio directory requests");
    const auto directory = json(R"([
        {"name":"Radio Un","url":"http://un.example/live","url_resolved":"https://un.example/live.mp3","stationuuid":"u1",
         "tags":"pop,rock","countrycode":"FR","codec":"MP3","bitrate":128,"lastcheckok":1},
        {"name":"Doublon","url_resolved":"https://un.example/live.mp3"},
        {"name":"","url_resolved":"https://:88/x","url":"http://deux.example:8000/flux","codec":"unknown","bitrate":0},
        {"name":"Hors ligne","url":"http://inactif.example/flux","lastcheckok":0},
        {"name":"Hors ligne","url":"http://inactif.example/flux","lastcheckok":false},
        {"name":"Sans lien","url":"ftp://x/y"},
        5])");
    const auto stations = media::ParseStations(directory);
    check(stations.size() == 2 && stations[0].url == L"https://un.example/live.mp3" && stations[0].uuid == L"u1" &&
          media::StationLabel(stations[0]) == L"Radio Un \u00B7 FR \u00B7 MP3 128 kbit/s" && stations[1].name == L"deux.example" &&
          stations[1].codec.empty() && media::StationLabel(stations[1]) == L"deux.example" &&
          media::ParseStations(directory, 1).size() == 1, "deduplicated and labeled stations");
    check(media::FormatTime(65) == L"1:05" && media::FormatTime(3725) == L"1:02:05" &&
          media::FormatTime(std::numeric_limits<double>::quiet_NaN()).empty() &&
          media::FormatTime(std::numeric_limits<double>::infinity()).empty() && media::FormatTime(-1).empty(), "displayed durations");

    net::JsonValue value;
    check(net::ParseJson(R"("\ud83c\udfb5 \u00e9")", value) && value.text == L"\U0001F3B5 \u00E9" &&
          !net::ParseJson("{", value) && !net::ParseJson("[1,]", value) && !net::ParseJson("1 2", value) &&
          !net::ParseJson(R"("\udfb5")", value) && !net::ParseJson(std::string(100, '[') + std::string(100, ']'), value) &&
          net::ParseJson("\xEF\xBB\xBF{\"a\":[1.5e2,true,null]}", value) && value.Find(L"a") &&
          value.Find(L"a")->items.size() == 3 && value.Find(L"a")->items[0].number == 150.0, "JSON parsing");

    using online::Content;
    using online::Service;
    constexpr auto none = std::string::npos;
    const auto link = [](const wchar_t* url) { return online::ParseServiceLink(url); };
    const auto yt = link(L"youtu.be/dQw4w9WgXcQ?t=1m30s");
    check(yt.service == Service::YouTube && yt.content == Content::Video && yt.id == L"dQw4w9WgXcQ" && yt.start == 90 &&
          yt.page == L"https://www.youtube.com/watch?v=dQw4w9WgXcQ", "youtu.be link with start time");
    const auto ytList = link(L"https://www.youtube.com/watch?v=dQw4w9WgXcQ&list=PL_liste-01&t=42");
    check(ytList.content == Content::Video && ytList.list == L"PL_liste-01" && ytList.start == 42 &&
          ytList.page == L"https://www.youtube.com/watch?v=dQw4w9WgXcQ&list=PL_liste-01", "YouTube video in a playlist");
    const auto ytPlaylist = link(L"https://m.youtube.com/playlist?list=PL_liste-01");
    check(ytPlaylist.content == Content::Playlist && ytPlaylist.id == L"PL_liste-01" &&
          ytPlaylist.page == L"https://www.youtube.com/playlist?list=PL_liste-01", "YouTube playlist");
    check(link(L"https://www.youtube.com/shorts/dQw4w9WgXcQ").id == L"dQw4w9WgXcQ" &&
          link(L"https://www.youtube-nocookie.com/embed/videoseries?list=PL_liste-01").content == Content::Playlist &&
          link(L"https://www.youtube.com/watch?v=trop-court").service == Service::None &&
          link(L"https://www.youtube.com/feed/trending").service == Service::None &&
          link(L"https://www.youtube.com:nan/watch?v=dQw4w9WgXcQ").service == Service::None &&
          link(L"https://notyoutube.com/watch?v=dQw4w9WgXcQ").service == Service::None, "YouTube link forms");
    check(online::ParseStartTime(L"90") == 90 && online::ParseStartTime(L"1h2m3s") == 3723 && online::ParseStartTime(L"1m30") == 0 &&
          online::ParseStartTime(L"abc") == 0 && online::ParseStartTime(L"99999999999999") == 359999, "playback start time (&t=)");
    const auto clip = link(L"https://clips.twitch.tv/DrolePetitClip-abc_12");
    check(clip.service == Service::Twitch && clip.content == Content::Clip && clip.id == L"DrolePetitClip-abc_12" &&
          link(L"https://www.twitch.tv/Chaine/clip/DrolePetitClip-abc_12").page == L"https://clips.twitch.tv/DrolePetitClip-abc_12",
          "Twitch clips");
    const auto vod = link(L"https://www.twitch.tv/videos/123456789?t=1h2m3s");
    check(vod.content == Content::Vod && vod.id == L"123456789" && vod.start == 3723, "Twitch video with start time");
    const auto channel = link(L"twitch.tv/Ma_Chaine");
    check(channel.content == Content::Channel && channel.id == L"ma_chaine" && channel.page == L"https://www.twitch.tv/ma_chaine" &&
          link(L"https://player.twitch.tv/?channel=Ma_Chaine&parent=x").id == L"ma_chaine" &&
          link(L"https://player.twitch.tv/?video=v42&time=1m").start == 60 &&
          link(L"https://www.twitch.tv/directory/all").service == Service::None &&
          link(L"https://www.twitch.tv/nom-avec-tiret").service == Service::None, "Twitch channels");
    const auto track = link(L"https://soundcloud.com/artiste/morceau-1?in=x");
    check(track.service == Service::SoundCloud && track.content == Content::Track && track.id == L"https://soundcloud.com/artiste/morceau-1" &&
          link(L"https://soundcloud.com/artiste").content == Content::Channel &&
          link(L"https://soundcloud.com/artiste/tracks").content == Content::Channel &&
          link(L"https://soundcloud.com/artiste/sets/album").content == Content::Playlist &&
          link(L"https://on.soundcloud.com/AbC12").content == Content::Track &&
          link(L"https://soundcloud.com/discover").service == Service::None, "SoundCloud links");

    const std::string embed = online::EmbedPage(ytList, 150);
    check(embed.find("const VOLUME=100;") != none &&
          embed.find("const VIDEO=\"dQw4w9WgXcQ\";\nconst LIST=\"PL_liste-01\";\nconst START=42;") != none &&
          online::EmbedPage(online::ServiceLink{}, 50).empty(), "embedded YouTube player page");
    check(online::EmbedPage(vod, 40).find("const OPTIONS={video:\"v123456789\",time:\"1h2m3s\"};") != none &&
          online::EmbedPage(channel, 40).find("const OPTIONS={channel:\"ma_chaine\"};") != none &&
          online::EmbedPage(clip, 40).find("const CLIP=\"DrolePetitClip-abc_12\";") != none &&
          online::EmbedPage(track, 40).find("const PAGE=\"https://soundcloud.com/artiste/morceau-1\";") != none,
          "embedded Twitch and SoundCloud player pages");
    check(online::JsonQuote(L"a\"b\\c\n</script>&'\u2028") == L"\"a\\\"b\\\\c\\n\\u003c/script\\u003e\\u0026\\u0027\\u2028\"",
          "text made safe inside a script");
    online::WebState web;
    check(online::ParseWebState(LR"({"type":"state","state":"playing","title":"T","position":12.5,"duration":-3})", web) &&
          web.state == L"playing" && web.title == L"T" && web.position == 12.5 && web.duration == 0.0 &&
          !online::ParseWebState(LR"({"type":"other","state":"playing"})", web) && !online::ParseWebState(LR"({"type":"state"})", web) &&
          online::WebCommand(L"seek", 12.5) == LR"({"cmd":"seek","value":12.500})", "embedded player messages");

    // Official player requirements: the Player panel (about 364 x 216 DIP) is too small for Twitch; videos
    // leave the hidden panel, SoundCloud sound does not; the overlay respects each service's minimum.
    const online::Viewport studioPanel{364, 216};
    check(online::FitsPanel(Service::YouTube, studioPanel, true) && !online::FitsPanel(Service::Twitch, studioPanel, true) &&
          online::FitsPanel(Service::Twitch, {400, 300}, true) && !online::FitsPanel(Service::YouTube, {199, 300}, true) &&
          !online::FitsPanel(Service::YouTube, studioPanel, false) && !online::FitsPanel(Service::Twitch, {800, 600}, false) &&
          online::FitsPanel(Service::SoundCloud, {10, 10}, false), "size and visibility of the official players");
    bool compactFits = true;
    for (const Service service : {Service::YouTube, Service::SoundCloud, Service::Twitch}) {
        const online::Viewport compact = online::CompactViewport(service);
        compactFits = compactFits && online::FitsPanel(service, compact, true) && compact.width * 9 >= compact.height * 16 &&
                      compact.width * 9 < (compact.height + 1) * 16;
    }
    check(compactFits && online::CompactViewport(Service::YouTube).width == 480 && online::CompactViewport(Service::Twitch).height == 300,
          "16:9 overlay window");

    check(online::SearchPageUrl(Service::YouTube, L"daft punk") == L"https://www.youtube.com/results?search_query=daft%20punk" &&
          online::SearchPageUrl(Service::SoundCloud, L"a") == L"https://soundcloud.com/search?q=a" &&
          online::SearchPageUrl(Service::Twitch, L"a") == L"https://www.twitch.tv/search?term=a" &&
          online::YouTubeSearchUrl(L"\u00E9t\u00E9", L"CLE", 99) ==
              L"https://www.googleapis.com/youtube/v3/search?part=snippet&type=video&videoEmbeddable=true&videoSyndicated=true"
              L"&maxResults=50&q=%C3%A9t%C3%A9&key=CLE", "search URLs");
    const auto ytResults = online::ParseYouTubeSearch(json(R"({"items":[
        {"id":{"videoId":"dQw4w9WgXcQ"},"snippet":{"title":"Rick &amp; Roll &#39;87","channelTitle":"Cha&quot;ine","liveBroadcastContent":"none"}},
        {"id":{"videoId":"court"},"snippet":{"title":"x"}},
        {"id":{"videoId":"abcdefghijk"},"snippet":{"title":"Direct","liveBroadcastContent":"live"}}]})"));
    check(ytResults.size() == 2 && ytResults[0].title == L"Rick & Roll '87" && ytResults[0].author == L"Cha\"ine" &&
          ytResults[0].url == L"https://www.youtube.com/watch?v=dQw4w9WgXcQ" && !ytResults[0].live && ytResults[1].live,
          "YouTube results");
    const auto scResults = online::ParseSoundCloudTracks(json(R"({"collection":[
        {"title":"Morceau","permalink_url":"https://soundcloud.com/artiste/morceau","duration":185000,"user":{"username":"Artiste"}},
        {"title":"Bloque","permalink_url":"https://soundcloud.com/artiste/b","access":"blocked"},
        {"title":"Bloque par le site","permalink_url":"https://soundcloud.com/artiste/e","policy":"BLOCK"},
        {"title":"Non lisible","permalink_url":"https://soundcloud.com/artiste/c","streamable":false},
        {"title":"Lien incomplet","permalink_url":"soundcloud.com/artiste/c"},
        {"title":"Ailleurs","permalink_url":"https://exemple.com/d"}]})"));
    check(scResults.size() == 1 && scResults[0].author == L"Artiste" && scResults[0].duration == 185.0 && scResults[0].detail == L"3:05",
          "playable SoundCloud results only");
    const auto channels = online::ParseTwitchChannels(json(R"({"data":[
        {"broadcaster_login":"hors_ligne","display_name":"Hors_Ligne","id":"1","is_live":false},
        {"broadcaster_login":"en_direct","display_name":"En_Direct","id":"2","is_live":true,"game_name":"Music"},
        {"broadcaster_login":"nom invalide","id":"3"}]})"));
    check(channels.size() == 2 && channels[0].title == L"En_Direct" && channels[0].live && channels[0].detail == L"Music" &&
          channels[0].url == L"https://www.twitch.tv/en_direct" && channels[1].id == L"1", "live Twitch channels first");
    const auto clips = online::ParseTwitchClips(json(R"({"data":[{"url":"https://clips.twitch.tv/Clip1","title":"C","duration":29.6},
        {"url":"https://exemple.com/x","title":"X"}]})"));
    const auto videos = online::ParseTwitchVideos(json(R"({"data":[{"url":"https://www.twitch.tv/videos/42","title":"V","duration":"1h2m3s"}]})"));
    check(clips.size() == 1 && clips[0].duration == 29.6 && videos.size() == 1 && videos[0].duration == 3723.0 &&
          videos[0].detail == L"1:02:03", "Twitch clips and videos");

    const auto ytBody = json(online::YouTubeWebSearchBody(L"\"a\" & <b>"));
    const net::JsonValue* ytClient = ytBody.Find(L"context") ? ytBody.Find(L"context")->Find(L"client") : nullptr;
    check(ytBody.String(L"query") == L"\"a\" & <b>" && ytBody.String(L"params") == L"EgIQAQ%3D%3D" && ytClient &&
          ytClient->String(L"clientName") == L"WEB", "keyless YouTube search request");
    const auto ytWeb = json(R"({"contents":{"sectionListRenderer":{"contents":[{"itemSectionRenderer":{"contents":[
        {"videoRenderer":{"videoId":"dQw4w9WgXcQ","title":{"runs":[{"text":"Rick "},{"text":"Roll"}]},
         "longBylineText":{"runs":[{"text":"Rick Astley"}]},"lengthText":{"simpleText":"3:33"}}},
        {"adSlotRenderer":{"videoId":"pubPubPub11"}},
        {"videoRenderer":{"videoId":"abcdefghijk","title":{"simpleText":"Direct"},"ownerText":{"runs":[{"text":"Chaine"}]},
         "badges":[{"metadataBadgeRenderer":{"style":"BADGE_STYLE_TYPE_LIVE_NOW"}}]}},
        {"videoRenderer":{"videoId":"upcomingvid","title":{"simpleText":"Bientot"},"upcomingEventData":{"startTime":"1"}}},
        {"videoRenderer":{"videoId":"court","title":{"simpleText":"x"}}},
        {"videoRenderer":{"videoId":"dQw4w9WgXcQ","title":{"simpleText":"Doublon"}}},
        {"videoRenderer":{"videoId":"BadClock_11","title":{"simpleText":"Heure"},"lengthText":{"simpleText":"1:75"}}},
        {"videoRenderer":{"videoId":"L0ngVideo_1","title":{"simpleText":"Long"},"lengthText":{"simpleText":"1:11:15"}}}]}}]}}})");
    const auto ytFound = online::ParseYouTubeWebSearch(ytWeb);
    check(ytFound.size() == 4 && ytFound[0].title == L"Rick Roll" && ytFound[0].author == L"Rick Astley" &&
          ytFound[0].url == L"https://www.youtube.com/watch?v=dQw4w9WgXcQ" && ytFound[0].duration == 213.0 &&
          ytFound[0].detail == L"3:33" && ytFound[1].live && ytFound[1].author == L"Chaine" && ytFound[1].detail.empty() &&
          ytFound[2].duration == 0.0 && ytFound[2].detail.empty() && ytFound[3].duration == 4275.0 &&
          ytFound[3].detail == L"1:11:15" && online::ParseYouTubeWebSearch(ytWeb, 2).size() == 2,
          "keyless YouTube results: videos only, live streams, no duplicate or upcoming video");
    const auto scScripts = online::SoundCloudScripts(R"(<script crossorigin src="https://a-v2.sndcdn.com/assets/0-abc.js"></script>
        <link href="https://a-v2.sndcdn.com/assets/style.css"><script src="https://a-v2.sndcdn.com/assets/55-8b1.js"></script>
        <script src="https://a-v2.sndcdn.com/assets/0-abc.js"></script><script src="https://a-v2.sndcdn.com/assets/0.js.map"></script>)");
    check(scScripts == std::vector<std::wstring>{L"https://a-v2.sndcdn.com/assets/0-abc.js", L"https://a-v2.sndcdn.com/assets/55-8b1.js"} &&
          online::WebClientId(R"({client_id:e,web_client_id:"ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ",client_id:"AbCdEfGhIjKlMnOpQrStUvWxYz012345"})") ==
              L"AbCdEfGhIjKlMnOpQrStUvWxYz012345" &&
          online::WebClientId(R"(headers:a,clientId="abcdefghijklmnopqrstuvwxyz0123",x)") == L"abcdefghijklmnopqrstuvwxyz0123" &&
          online::WebClientId(R"({"client_id": "AbCdEfGhIjKlMnOpQrStUvWxYz012345"})") == L"AbCdEfGhIjKlMnOpQrStUvWxYz012345" &&
          online::WebClientId(R"(client_id:"court",clientId="a-b")").empty() &&
          online::SoundCloudWebSearchUrl(L"daft punk", L"ID", 500) ==
              L"https://api-v2.soundcloud.com/search/tracks?q=daft%20punk&limit=200&client_id=ID",
          "public client id and keyless SoundCloud search");
    const auto gqlChannels = json(online::TwitchWebQuery(online::TwitchKind::Channels, L"a\"b", 20));
    const auto gqlClips = json(online::TwitchWebQuery(online::TwitchKind::Clips, L"41719107", 500));
    const auto gqlVideos = json(online::TwitchWebQuery(online::TwitchKind::Videos, L"41719107", 0));
    const auto variable = [](const net::JsonValue& query, std::wstring_view name) {
        const net::JsonValue* variables = query.Find(L"variables");
        return variables ? variables->String(name) : std::wstring();
    };
    check(variable(gqlChannels, L"q") == L"a\"b" && gqlChannels.String(L"query").find(L"index:CHANNEL,limit:20") != std::wstring::npos &&
          variable(gqlClips, L"id") == L"41719107" && gqlClips.String(L"query").find(L"clips(first:100,") != std::wstring::npos &&
          variable(gqlVideos, L"id") == L"41719107" && gqlVideos.String(L"query").find(L"videos(first:1,") != std::wstring::npos,
          "keyless Twitch GQL requests");
    const auto gqlFound = online::ParseTwitchWeb(json(R"({"data":{"searchFor":{"channels":{"items":[
        {"id":"1","login":"hors_ligne","displayName":"Hors_Ligne","broadcastSettings":{"title":"Titre"},"stream":null},
        {"id":"2","login":"En_Direct","displayName":"En_Direct","broadcastSettings":{"title":"Live"},"stream":{"game":{"name":"Music"}}},
        {"id":"3","login":"nom invalide"}]}}}})"), online::TwitchKind::Channels);
    const auto gqlClipList = online::ParseTwitchWeb(json(R"({"data":{"user":{"clips":{"edges":[
        {"node":{"slug":"Fun-Clip_1","title":"C","durationSeconds":29,"broadcaster":{"displayName":"ZeratoR"}}},
        {"node":{"slug":"x?clip=y","title":"X"}},{"node":null}]}}}})"), online::TwitchKind::Clips);
    const auto gqlVideoList = online::ParseTwitchWeb(json(R"({"data":{"user":{"videos":{"edges":[
        {"node":{"id":"42","title":"V","lengthSeconds":3723,"owner":{"displayName":"O"}}},{"node":{"id":"abc"}}]}}}})"),
        online::TwitchKind::Videos);
    check(gqlFound.size() == 2 && gqlFound[0].live && gqlFound[0].url == L"https://www.twitch.tv/en_direct" &&
          gqlFound[0].detail == L"Music" && gqlFound[0].author == L"Live" && !gqlFound[1].live && gqlFound[1].id == L"1" &&
          gqlFound[1].author == L"Titre" && gqlClipList.size() == 1 && gqlClipList[0].url == L"https://clips.twitch.tv/Fun-Clip_1" &&
          gqlClipList[0].author == L"ZeratoR" && gqlClipList[0].detail == L"0:29" && gqlVideoList.size() == 1 &&
          gqlVideoList[0].url == L"https://www.twitch.tv/videos/42" && gqlVideoList[0].detail == L"1:02:03" &&
          online::ParseTwitchWeb(json(R"({"data":{"user":null}})"), online::TwitchKind::Clips).empty() &&
          online::ServiceError(json(R"({"errors":[{"message":"Cannot query field"}]})")) == L"Cannot query field",
          "keyless Twitch channels, clips and videos");
    check(online::DecodeEntities(L"&lt;a&gt; &#233;&#xE9; &bogus; &#55296; &") == L"<a> \u00E9\u00E9 &bogus; &#55296; &" &&
          online::ServiceError(json(R"({"error":{"code":403,"message":"Quota &quot;d\u00e9pass\u00e9&quot;"}})")) ==
              L"Quota \"d\u00E9pass\u00E9\"" &&
          online::ServiceError(json(R"({"status":401,"message":"invalid token"})")) == L"invalid token" &&
          online::ServiceError(json(R"({"error":"invalid_client"})")) == L"invalid_client" && online::ServiceError(json("[]")).empty(),
          "HTML entities and service error messages");
    online::SearchCache cache;
    const auto t0 = online::SearchCache::Clock::now();
    std::vector<online::SearchResult> cached;
    cache.Store(L"q", {online::SearchResult{.title = L"A"}}, t0);
    check(cache.Find(L"q", cached, t0 + std::chrono::minutes(29)) && cached.size() == 1 && cached[0].title == L"A" &&
          !cache.Find(L"q", cached, t0 + std::chrono::minutes(30)) && !cache.Find(L"q", cached, t0), "results kept in memory for 30 min");
    for (int i = 0; i <= 50; ++i) cache.Store(std::to_wstring(i), {}, t0);
    check(!cache.Find(L"0", cached, t0) && cache.Find(L"1", cached, t0) && cache.Find(L"50", cached, t0), "at most 50 searches kept");
    const auto sealed = online::Protect(L"cl\u00E9-secr\u00E8te");
    check(online::Protect(L"").empty() && !sealed.empty() && online::Unprotect(sealed) == L"cl\u00E9-secr\u00E8te" &&
          online::Unprotect({1, 2, 3}).empty(), "keys encrypted with DPAPI");

    const auto fromVideo = media::TrackFromTitle(L"Daft Punk - Get Lucky (Official Video)", L"DaftPunkVEVO");
    const auto fromAuthor = media::TrackFromTitle(L"Get Lucky [Official Audio]", L"Daft Punk - Topic");
    check(fromVideo.artist == L"Daft Punk" && fromVideo.title == L"Get Lucky" && fromAuthor.artist == L"Daft Punk" &&
          fromAuthor.title == L"Get Lucky" && media::TrackFromTitle(L"Song (Remix)", L"AdeleVEVO").artist == L"Adele" &&
          media::TrackFromTitle(L"Song (Remix)", L"x").title == L"Song (Remix)", "artist and title of videos");

    const auto close = [](double a, double b) { return std::abs(a - b) < 1e-6; };
    const auto srt = subtitles::Parse(L"\uFEFF1\r\n00:00:01,000 --> 00:00:04,500\r\n<i>Bonjour</i> &amp; {\\an8}bienvenue\r\n\r\n"
                                      L"2\r\n00:00:03,000 --> 00:00:05,000\r\nDeuxieme\r\nligne\r\n\r\n"
                                      L"3\r\n00:00:09,000 --> 00:00:08,000\r\nInvalide\r\n");
    check(srt.size() == 2 && srt[0].start == 1.0 && srt[0].end == 4.5 && srt[0].text == L"Bonjour & bienvenue" &&
          srt[1].text == L"Deuxieme\nligne", "SRT subtitles");
    check(subtitles::Find(srt, 0.5) == nullptr && subtitles::Find(srt, 2.0) == &srt[0] && subtitles::Find(srt, 3.5) == &srt[1] &&
          subtitles::Find(srt, 5.5) == nullptr, "subtitle shown at each moment");
    const auto vtt = subtitles::Parse(L"WEBVTT\n\nNOTE commentaire\n\n00:01.000 --> 00:10.000 align:start position:10%\n<v Jean>Long</v>\n\n"
                                      L"intro\n00:02.000 --> 00:03.000\n<c.jaune>Court</c>\n");
    check(vtt.size() == 2 && vtt[0].text == L"Long" && vtt[1].text == L"Court" && vtt[1].start == 2.0 &&
          subtitles::Find(vtt, 5.0) == &vtt[0], "overlapping WebVTT subtitles");
    check(close(subtitles::ParseTimestamp(L"01:02:03,456"), 3723.456) && close(subtitles::ParseTimestamp(L"02:03.5"), 123.5) &&
          subtitles::ParseTimestamp(L"61:00") < 0 && subtitles::ParseTimestamp(L"12") < 0 && subtitles::ParseTimestamp(L"00:01,") < 0 &&
          subtitles::StripTags(L"a&lrm;b &nbsp;<b>c</b>") == L"ab  c", "subtitle timestamps and tags");
    check(subtitles::DecodeText(std::string("\xFF\xFE\xE9\x00t\x00\xE9\x00", 8)) == L"\u00E9t\u00E9" &&
          subtitles::DecodeText(std::string("\xFE\xFF\x00\xE9\x00t", 6)) == L"\u00E9t" &&
          subtitles::DecodeText("\xEF\xBB\xBF\xC3\xA9") == L"\u00E9" && subtitles::DecodeText("\xC3\xA9t\xC3\xA9") == L"\u00E9t\u00E9" &&
          !subtitles::DecodeText("\xE9t\xE9").empty(), "subtitle encodings (UTF-16, UTF-8, ANSI)");
    std::error_code fsError;
    const auto folder = std::filesystem::temp_directory_path() / (L"maximus-subtitles-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(folder, fsError);
    for (const wchar_t* name : {L"Film.mkv", L"Film.srt", L"Film.en.vtt", L"Film.fr.forced.srt", L"Filmographie.srt", L"Autre.srt"})
        std::ofstream(folder / name) << "1\n00:00:01,000 --> 00:00:02,000\nx\n";
    const auto sidecars = subtitles::FindSidecars(folder / L"Film.mkv", L"fr");
    std::vector<subtitles::Cue> loaded;
    check(sidecars.size() == 3 && sidecars[0].filename() == L"Film.fr.forced.srt" && sidecars[1].filename() == L"Film.srt" &&
          sidecars[2].filename() == L"Film.en.vtt" && subtitles::LoadSubtitles(sidecars[0], loaded) && loaded.size() == 1 &&
          !subtitles::IsSubtitleFile(folder / L"Film.mkv"), "subtitles next to the video, chosen language first");
    std::filesystem::remove_all(folder, fsError);

    check(cast::XmlEscape(L"<a href=\"x\">&'\x01") == L"&lt;a href=&quot;x&quot;&gt;&amp;&apos; " &&
          cast::XmlUnescape(L"&lt;&amp;lt;&gt;&quot;&apos;&bogus;") == L"<&lt;>\"'&bogus;", "device XML");
    cast::Renderer renderer;
    const wchar_t description[] = LR"(<?xml version="1.0"?><root xmlns="urn:schemas-upnp-org:device-1-0"><device>
<friendlyName>Salon &amp; TV</friendlyName><UDN>uuid:1234</UDN><serviceList>
<service><serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType><controlURL>/rc</controlURL></service>
<service><serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType><controlURL>/upnp/control/AVTransport1</controlURL></service>
</serviceList></device></root>)";
    const bool described = cast::ParseDescription(description, L"http://192.168.1.20:49152/description.xml", renderer);
    check(described && renderer.name == L"Salon & TV" && renderer.udn == L"uuid:1234" &&
          renderer.control == L"http://192.168.1.20:49152/upnp/control/AVTransport1", "description of a DLNA device");
    check(!cast::ParseDescription(L"<root><device><friendlyName/></device></root>", L"http://10.0.0.5:8080/d.xml", renderer) &&
          renderer.name == L"10.0.0.5", "device without an AVTransport player");
    check(cast::SsdpLocation("HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=1800\r\nLocation:  http://192.168.1.20:49152/d.xml \r\nST: x\r\n\r\n") ==
              L"http://192.168.1.20:49152/d.xml" &&
          cast::SsdpLocation("HTTP/1.1 200 OK\r\nLOCATION: file:///c:/x\r\n").empty(), "SSDP response");
    check(cast::MimeType(L"C:\\Films\\Film.MKV", true) == L"video/x-matroska" && cast::MimeType(L"https://h/a.flac?x=1.mp4", false) == L"audio/flac" &&
          cast::MimeType(L"https://h/live.m3u8", false) == L"application/vnd.apple.mpegurl" &&
          cast::MimeType(L"https://h.example/flux", false) == L"audio/mpeg" && cast::MimeType(L"https://h.example/flux", true) == L"video/mp4",
          "MIME types sent to devices");
    const std::wstring didl = cast::Didl(L"Film <1>", L"http://h/a?x=1&y=2", L"video/mp4", false);
    check(didl.find(L"<dc:title>Film &lt;1&gt;</dc:title><upnp:class>object.item.videoItem</upnp:class>") != none &&
          didl.find(L"http-get:*:video/mp4:DLNA.ORG_OP=01;") != none && didl.find(L">http://h/a?x=1&amp;y=2</res>") != none &&
          cast::Didl(L"Radio", L"http://r/live", L"audio/mpeg", true)
                  .find(L"audioBroadcast</upnp:class><res protocolInfo=\"http-get:*:audio/mpeg:*\"") != none,
          "DIDL-Lite metadata");
    check(cast::SoapEnvelope(L"SetAVTransportURI", {{L"InstanceID", L"0"}, {L"CurrentURI", L"http://h/a&b"}})
                  .find("<u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"><InstanceID>0</InstanceID>"
                        "<CurrentURI>http://h/a&amp;b</CurrentURI></u:SetAVTransportURI>") != none, "AVTransport SOAP command");
    uint64_t first = 0, last = 0;
    check(cast::ParseRange("bytes=10-19", 100, first, last) && first == 10 && last == 19 &&
          cast::ParseRange("bytes=90-", 100, first, last) && first == 90 && last == 99 &&
          cast::ParseRange("bytes=-30", 100, first, last) && first == 70 && last == 99 &&
          cast::ParseRange("bytes=50-500", 100, first, last) && last == 99 && !cast::ParseRange("bytes=100-", 100, first, last) &&
          !cast::ParseRange("bytes=20-10", 100, first, last) && !cast::ParseRange("octets=1-2", 100, first, last) &&
          !cast::ParseRange("bytes=-0", 100, first, last), "HTTP byte ranges");
    const auto served = std::filesystem::temp_directory_path() / (L"maximus-cast-" + std::to_wstring(GetCurrentProcessId()) + L" \u00E9.mp3");
    std::string bytes, middle;
    for (int i = 0; i < 100; ++i) bytes += static_cast<char>(i);
    for (int i = 10; i < 20; ++i) middle += static_cast<char>(i);
    std::ofstream(served, std::ios::binary) << bytes;
    {
        cast::FileServer server;
        std::wstring address;
        const HRESULT hr = server.Serve(served, L"127.0.0.1", address);
        const auto send = [](const wchar_t* method, const std::wstring& url, const wchar_t* headers) {
            net::HttpResult result;
            if (FAILED(net::HttpSend({.method = method, .url = url, .headers = headers, .direct = true}, result))) result = {};
            return result;
        };
        const auto whole = send(L"GET", address, L"");
        const auto part = send(L"GET", address, L"Range: bytes=10-19\r\n");
        const auto head = send(L"HEAD", address, L"");
        const auto outside = send(L"GET", address, L"Range: bytes=200-\r\n");
        const auto missing = send(L"GET", address.substr(0, address.rfind(L'/')) + L"/autre.mp3", L"");
        const auto post = send(L"POST", address, L"");
        net::HttpResult probe, miss;
        const auto missingUrl = address.substr(0, address.rfind(L'/')) + L"/absent.mp3";
        const auto probeMode = net::HttpRequest::MediaRead::Probe;
        check(SUCCEEDED(hr) && RedirectedMedia(address, bytes), "the base for relative links is the address after redirection");
        check(SUCCEEDED(net::HttpSend({.url = address, .maxBytes = 1, .direct = true, .mediaRead = probeMode}, probe)) &&
              probe.status == 200 && probe.body.empty() && media::IsWebLink(probe.finalUrl) &&
              SUCCEEDED(net::HttpSend({.url = missingUrl, .maxBytes = 1, .direct = true, .mediaRead = probeMode}, miss)) &&
              miss.status == 404 && miss.body.empty(), "availability probe: real HTTP over loopback, without downloading the stream");
        check(SUCCEEDED(hr) && address.starts_with(L"http://127.0.0.1:") && address.ends_with(L"%20%C3%A9.mp3") && server.Serving() &&
              whole.status == 200 && whole.body == bytes && part.status == 206 && part.body == middle && head.status == 200 &&
              head.body.empty() && outside.status == 416 && missing.status == 404 && post.status == 405,
              "local file served to devices (ranges, errors)");
    }
    std::filesystem::remove(served, fsError);

    const std::wstring written = media::WritePlaylist({{L"Info, 24/7", L"http://tv.example/info.m3u8", L"Actualit\u00E9s \"FR\"", L"http://tv.example/logo.png"},
                                                       {L"Vide", L""}, {L"Commentaire", L"#EXTINF"}, {L"Radio", L"http://r.example/live"}});
    check(written == L"#EXTM3U\r\n#EXTINF:-1 tvg-logo=\"http://tv.example/logo.png\" group-title=\"Actualit\u00E9s 'FR'\",Info, 24/7\r\n"
                     L"http://tv.example/info.m3u8\r\n#EXTINF:-1,Radio\r\nhttp://r.example/live\r\n", "saved M3U playlist");
    const auto reread = media::ParsePlaylist(written + L"#EXTINF:-1 tvg-name=\"Sport, direct\",\r\n#EXTGRP:Sports\r\nhttp://tv.example/sport\r\n",
                                             L"C:\\Listes\\tv.m3u8", media::kChannelEntries);
    check(reread.entries.size() == 3 && reread.entries[0].title == L"Info, 24/7" && reread.entries[0].group == L"Actualit\u00E9s 'FR'" &&
          reread.entries[0].logo == L"http://tv.example/logo.png" && reread.entries[1].group.empty() &&
          reread.entries[2].title == L"Sport, direct" && reread.entries[2].group == L"Sports", "IPTV channels: groups, logos and names");

    bool listed = true;
    for (const wchar_t* ext : {L"mp4", L"mkv", L"avi", L"flac", L"mov", L"wmv", L"mp3", L"aac", L"ogg", L"webm"})
        listed = listed && formats::IsMediaFile(std::wstring(L"x.") + ext);
    check(listed && formats::IsVideoExtension(L".MKV") && formats::IsVideoExtension(L"webm") && !formats::IsVideoExtension(L"flac") &&
          formats::IsMediaFile(L"C:\\a\\film.MOV") && !formats::IsMediaFile(L"d.srt") && !formats::IsMediaFile(L"sans-extension") &&
          formats::OpenFileFilter().starts_with(L"*.mp3;*.aac;") && formats::OpenFileFilter().ends_with(L";" + formats::PlaylistPatterns()) &&
          formats::PlaylistPatterns().starts_with(L"*.m3u;*.m3u8;*.pls;*.asx;") && formats::PlaylistPatterns().ends_with(L";*.cue;*.mpcpl") &&
          formats::StoreUri(L"9NMZLZ57R3T7") == L"ms-windows-store://pdp/?ProductId=9NMZLZ57R3T7", "recognized file formats");
    if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
        const formats::Report report = formats::Inspect();
        check(report.codecs.size() == 18 && formats::Describe(report).find(L"H.264 (AVC)") != std::wstring::npos, "decoder inventory");
        std::wstring available;
        for (const auto& codec : report.codecs)
            if (codec.available) available += (available.empty() ? L"" : L", ") + codec.name + (codec.hardware ? L" (GPU)" : L"");
        const auto hdr = std::count_if(report.displays.begin(), report.displays.end(), [](const formats::Display& d) { return d.hdr; });
        std::printf("Available Windows decoders: %ls; %zu playable file types; %zu display(s), %d of them HDR.\n",
                    available.c_str(), report.containers.size(), report.displays.size(), static_cast<int>(hdr));
        CoUninitialize();
    }

    // The Network source without its window: UPnP documents, the commands sent to a media server, and Windows folders.
    {
        const FakeWebScope web;
        const std::atomic<bool> running{false}, cancelled{true};
        const auto approx = [](double value, double expected) { return value > expected - 1e-6 && value < expected + 1e-6; };
        const auto asked = [] {
            const std::scoped_lock hold(fakeMedia.guard);
            return std::pair{fakeMedia.container, fakeMedia.criteria};
        };
        const std::wstring storageService = L"urn:schemas-upnp-org:service:ContentDirectory:1";
        const netmedia::Server nas = FakeNas();

        netmedia::Server parsed;
        check(netmedia::ParseServer(
                  L"<root><URLBase>http://192.168.1.5:8200/</URLBase><device><friendlyName>Living &amp; Co</friendlyName><UDN>uuid:cds-1</UDN>"
                  L"<serviceList><service><serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>"
                  L"<controlURL>/ctl/ConnectionMgr</controlURL></service><service><serviceType>" + storageService +
                      L"</serviceType><controlURL>/ctl/ContentDir</controlURL></service></serviceList></device></root>",
                  L"http://192.168.1.5:8200/desc.xml", parsed) &&
                  parsed.kind == netmedia::Kind::Upnp && parsed.name == L"Living & Co" && parsed.id == L"uuid:cds-1" &&
                  parsed.control == L"http://192.168.1.5:8200/ctl/ContentDir" && parsed.service == storageService &&
                  parsed.location == L"http://192.168.1.5:8200/desc.xml",
              "media server description: the ContentDirectory service among the others");
        check(netmedia::ParseServer(L"<root><device><friendlyName>Box</friendlyName><serviceList><service><serviceType>"
                                    L"urn:schemas-upnp-org:service:ContentDirectory:2</serviceType><controlURL>upnp/control/cds</controlURL>"
                                    L"</service></serviceList></device></root>",
                                    L"http://10.0.0.7:49152/desc.xml", parsed) &&
                  parsed.name == L"Box" && parsed.id.empty() && parsed.control == L"http://10.0.0.7:49152/upnp/control/cds" &&
                  parsed.service.ends_with(L":ContentDirectory:2"),
              "media server description: relative control address without URLBase");
        check(!netmedia::ParseServer(L"<root><device><serviceList><service><serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
                                     L"<controlURL>/ctl/AV</controlURL></service></serviceList></device></root>",
                                     L"http://10.0.0.7:49152/desc.xml", parsed) &&
                  parsed.name == L"10.0.0.7" && parsed.control.empty(),
              "device without a ContentDirectory service");

        check(approx(netmedia::ParseDuration(L"0:03:25.000"), 205.0) && approx(netmedia::ParseDuration(L"1:02:03"), 3723.0) &&
                  approx(netmedia::ParseDuration(L"1:02"), 62.0) && approx(netmedia::ParseDuration(L"42"), 42.0) &&
                  approx(netmedia::ParseDuration(L" 0:00:07.5 "), 7.5) && netmedia::ParseDuration(L"abc") == 0.0 &&
                  netmedia::ParseDuration(L"1:2:3:4") == 0.0 && netmedia::ParseDuration(L"1:") == 0.0 && netmedia::ParseDuration(L"") == 0.0,
              "UPnP durations");

        const auto objects = netmedia::ParseDidl(
            L"<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
            L"xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\">"
            L"<container id=\"7\" parentID=\"0\"><dc:title>Rock &amp; Pop</dc:title><upnp:class>object.container</upnp:class></container>"
            L"<container id=\"8\" parentID=\"0\"><upnp:class>object.container</upnp:class></container>"
            L"<item id=\"i1\" parentID=\"7\"><dc:title>Song</dc:title><dc:creator>Creator</dc:creator><upnp:artist>Artist</upnp:artist>"
            L"<upnp:album>Album</upnp:album><upnp:class>object.item.audioItem.musicTrack</upnp:class>"
            L"<res protocolInfo=\"rtsp-rtp-udp:*:audio/mpeg:*\">rtsp://h/live</res>"
            L"<res protocolInfo=\"http-get:*:audio/mpeg:*\" duration=\"0:04:05.500\">http://h:80/a b.mp3</res></item>"
            L"<item id=\"i2\" parentID=\"7\"><dc:title>Photo</dc:title><upnp:class>object.item.imageItem.photo</upnp:class>"
            L"<res protocolInfo=\"http-get:*:image/jpeg:*\">http://h/p.jpg</res></item>"
            L"<item id=\"i3\" parentID=\"7\"><dc:title>No resource</dc:title><upnp:class>object.item.audioItem</upnp:class></item>"
            L"<item parentID=\"7\"><dc:title>No id</dc:title><res protocolInfo=\"http-get:*:audio/mpeg:*\">http://h/x.mp3</res></item>"
            L"<item id=\"i4\" parentID=\"7\"><dc:creator>Only creator</dc:creator><upnp:class>object.item.videoItem</upnp:class>"
            L"<res protocolInfo=\"http-get:*:video/mp4:*\">http://h/Track%2001.mp4</res></item></DIDL-Lite>");
        check(objects.size() == 4 && objects[0].folder && objects[0].node == L"7" && objects[0].title == L"Rock & Pop" && objects[1].folder &&
                  objects[1].node == L"8" && objects[1].title == L"8" && !objects[2].folder && objects[2].title == L"Song" &&
                  objects[2].artist == L"Artist" && objects[2].album == L"Album" && objects[2].url == L"http://h:80/a%20b.mp3" &&
                  approx(objects[2].duration, 245.5) && objects[3].title == L"Track 01" && objects[3].artist == L"Only creator" &&
                  objects[3].url == L"http://h/Track%2001.mp4" && objects[3].duration == 0.0,
              "DIDL-Lite: folders, tracks, escaped titles, the playable address, images and objects without address left out");

        const std::wstring blueGroup = L"(dc:title contains \"blue\" or upnp:artist contains \"blue\" or upnp:album contains \"blue\")",
                           moonGroup = L"(dc:title contains \"moon\" or upnp:artist contains \"moon\" or upnp:album contains \"moon\")",
                           audioVideo = L" and (upnp:class derivedfrom \"object.item.audioItem\" or upnp:class derivedfrom \"object.item.videoItem\")";
        const std::wstring manyWords = netmedia::SearchCriteria(L"dc:title", L"a b c d e f g h");
        check(netmedia::SearchCriteria(L"dc:title, upnp:artist ,upnp:album,upnp:class", L"  blue   moon ") == blueGroup + L" and " + moonGroup + audioVideo &&
                  netmedia::SearchCriteria(L"*", L"blue") == blueGroup + audioVideo &&
                  netmedia::SearchCriteria(L"dc:title,upnp:album", L"blue") == L"(dc:title contains \"blue\" or upnp:album contains \"blue\")" &&
                  netmedia::SearchCriteria(L"dc:title", L"a\"b\\c") == L"(dc:title contains \"a\\\"b\\\\c\")" &&
                  netmedia::SearchCriteria(L"upnp:class,dc:date", L"blue").empty() && netmedia::SearchCriteria(L"", L"blue").empty() &&
                  netmedia::SearchCriteria(L"dc:title", L"   ").empty() &&
                  std::count(manyWords.begin(), manyWords.end(), L'(') == 6 && manyWords.find(L"\"g\"") == std::wstring::npos,
              "UPnP search criteria: words, supported properties, class filter, escaping, six words at most");

        check(netmedia::NormalizeShare(L"\\\\nas") == L"\\\\nas" && netmedia::NormalizeShare(L"  \\\\nas\\music\\jazz\\  ") == L"\\\\nas\\music\\jazz" &&
                  netmedia::NormalizeShare(L"//nas/music") == L"\\\\nas\\music" && netmedia::NormalizeShare(L"smb://NAS/Music/") == L"\\\\NAS\\Music" &&
                  netmedia::NormalizeShare(L"SMB://nas/music") == L"\\\\nas\\music" && netmedia::NormalizeShare(L"file://nas/music") == L"\\\\nas\\music",
              "shared folder typed in several ways");
        bool refused = true;
        for (const wchar_t* text : {L"", L"music", L"C:\\Music", L"\\\\", L"\\\\\\x", L"\\\\?\\C:\\x", L"\\\\.\\pipe\\x", L"\\\\nas\\mu*sic",
                                    L"\\\\nas\\\\music", L"https://nas/music", L"\\"})
            refused = refused && netmedia::NormalizeShare(text).empty();
        check(refused, "what is not a shared folder is refused");
        check(netmedia::IsNetworkPath(L"\\\\nas\\music\\a.mp3") && netmedia::IsNetworkPath(L"\\\\?\\UNC\\nas\\music\\a.mp3") &&
                  netmedia::IsNetworkPath(L"\\\\?\\unc\\nas\\music") && !netmedia::IsNetworkPath(L"\\\\?\\C:\\x") &&
                  !netmedia::IsNetworkPath(L"\\\\.\\pipe\\x") && !netmedia::IsNetworkPath(std::filesystem::temp_directory_path().wstring()) &&
                  !netmedia::IsNetworkPath(L"music\\a.mp3") && !netmedia::IsNetworkPath(L"https://nas/a.mp3") && !netmedia::IsNetworkPath(L""),
              "network files recognized by their path");

        const netmedia::Server drive{.kind = netmedia::Kind::Windows, .name = L"Z: (\\\\nas\\music)", .id = L"Z:\\", .mapped = true};
        const netmedia::Server computer{.kind = netmedia::Kind::Windows, .name = L"NAS", .id = L"\\\\NAS"};
        const netmedia::Server folderServer = netmedia::ShareServer(L"\\\\nas\\music");
        check(netmedia::Label(nas) == std::wstring(L"Living room NAS \u2014 ") + Tr(L"Media server (DLNA)") &&
                  netmedia::Label(drive) == std::wstring(L"Z: (\\\\nas\\music) \u2014 ") + Tr(L"Mapped drive") &&
                  netmedia::Label(computer) == std::wstring(L"NAS \u2014 ") + Tr(L"Windows computer") &&
                  netmedia::Label(folderServer) == std::wstring(L"\\\\nas\\music \u2014 ") + Tr(L"Shared folder") && folderServer.added &&
                  folderServer.kind == netmedia::Kind::Windows && folderServer.id == folderServer.name && netmedia::Root(nas) == L"0" &&
                  netmedia::Root(computer) == L"\\\\NAS" && netmedia::Root(drive) == L"Z:\\" && !nas.added && !drive.added,
              "server labels and where browsing starts");
        netmedia::Listing denied, answered, unreadable;
        denied.error = HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
        answered.error = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        answered.message = L"No such object (701)";
        unreadable.error = HRESULT_FROM_WIN32(ERROR_BAD_NETPATH);
        check(netmedia::ErrorText(denied) == Tr(L"Access denied. Open this location once in File Explorer to sign in, then try again.") &&
                  netmedia::ErrorText(answered) == TrFormat(L"The server answered: %ls", L"No such object (701)") &&
                  netmedia::ErrorText(unreadable) == TrFormat(L"This location cannot be read (error 0x%08lX).", 0x80070035ul),
              "error texts of a listing");

        fakeMedia.browses = 0;
        fakeMedia.searches = 0;
        fakeMedia.capabilities = 0;
        const auto top = netmedia::Browse(nas, L"0", running);
        check(SUCCEEDED(top.error) && !top.truncated && top.entries.size() == 4 && top.entries[0].folder && top.entries[0].node == L"1" &&
                  top.entries[0].title == L"Albums" && top.entries[1].title == L"Empty" && top.entries[2].title == L"Broken" &&
                  !top.entries[3].folder && top.entries[3].title == L"Root track" && top.entries[3].artist == L"Root Artist" &&
                  top.entries[3].url == L"http://media.invalid:8200/media/root.mp3" && approx(top.entries[3].duration, 42.0) &&
                  fakeMedia.browses == 1,
              "UPnP Browse: folders first, then the tracks with their details, in one command");
        const auto albums = netmedia::Browse(nas, L"1", running);
        check(SUCCEEDED(albums.error) && albums.entries.size() == 4 && albums.entries[0].folder && albums.entries[0].node == L"1.1" &&
                  albums.entries[0].title == L"Blue" && albums.entries[1].title == L"Song A" && albums.entries[1].artist == L"Artist A" &&
                  albums.entries[1].album == L"Blue" && approx(albums.entries[1].duration, 205.0) && albums.entries[2].title == L"Rock & Roll" &&
                  albums.entries[2].url == L"http://media.invalid:8200/media/rock%20roll.mp3" && albums.entries[3].title == L"Clip" &&
                  approx(albums.entries[3].duration, 3723.0),
              "UPnP Browse: pictures and streams that are not served over HTTP left out, spaces of addresses escaped");
        const auto vacant = netmedia::Browse(nas, L"2", running);
        const auto broken = netmedia::Browse(nas, L"3", running);
        check(SUCCEEDED(vacant.error) && vacant.entries.empty() && !vacant.truncated && FAILED(broken.error) && broken.entries.empty() &&
                  broken.message == L"No such object (701)",
              "UPnP Browse: an empty folder, and the error that the server gives");

        int before = fakeMedia.browses;
        const auto paged = netmedia::Browse(nas, L"9", running);
        check(SUCCEEDED(paged.error) && paged.entries.size() == 450 && !paged.truncated && paged.entries.front().title == L"Track 1" &&
                  paged.entries.back().title == L"Track 450" && fakeMedia.browses == before + 3,
              "UPnP Browse: a long folder is read page after page");
        before = fakeMedia.browses;
        fakeMedia.unknownTotal = true;
        const auto unsure = netmedia::Browse(nas, L"9", running);
        fakeMedia.unknownTotal = false;
        check(SUCCEEDED(unsure.error) && unsure.entries.size() == 450 && !unsure.truncated && fakeMedia.browses == before + 3,
              "UPnP Browse: a server that does not say how many objects there are");
        before = fakeMedia.browses;
        const auto huge = netmedia::Browse(nas, L"10", running);
        check(SUCCEEDED(huge.error) && huge.entries.size() == netmedia::kMaxEntries && huge.truncated && huge.entries.back().title == L"Track 5000" &&
                  fakeMedia.browses == before + 25,
              "UPnP Browse: a folder of 6000 objects is cut at 5000 and says so");
        fakeMedia.rawResult = true;
        const auto raw = netmedia::Browse(nas, L"1", running);
        fakeMedia.rawResult = false;
        check(SUCCEEDED(raw.error) && raw.entries.size() == 4 && raw.entries[1].title == L"Song A" && raw.entries[2].title == L"Rock & Roll",
              "UPnP Browse: a server that does not escape the DIDL-Lite document");
        before = fakeMedia.browses;
        const auto interrupted = netmedia::Browse(nas, L"1", cancelled);
        check(SUCCEEDED(interrupted.error) && interrupted.entries.empty() && fakeMedia.browses == before, "UPnP Browse: nothing is asked once cancelled");
        fakeWeb.down = true;
        const auto offline = netmedia::Browse(nas, L"0", running);
        fakeWeb.down = false;
        check(offline.error == kCannotConnect && offline.entries.empty() && offline.message.empty() &&
                  netmedia::ErrorText(offline) == TrFormat(L"This location cannot be read (error 0x%08lX).", static_cast<unsigned long>(kCannotConnect)),
              "UPnP Browse: a server that cannot be reached");

        fakeMedia.searches = 0;
        fakeMedia.capabilities = 0;
        const auto matches = netmedia::Search(nas, L"0", L"blue", running);
        check(SUCCEEDED(matches.error) && matches.entries.size() == 2 && matches.entries[0].title == L"Song A" &&
                  matches.entries[1].title == L"Blue Song" && fakeMedia.searches == 1 && fakeMedia.capabilities == 1 && asked().first == "0" &&
                  asked().second == net::WideToUtf8(blueGroup + audioVideo),
              "UPnP Search: the server searches by title, artist and album, limited to audio and video");
        const auto below = netmedia::Search(nas, L"1.1", L"song", running);
        check(below.entries.size() == 1 && below.entries[0].title == L"Blue Song" && asked().first == "1.1", "UPnP Search: only below the folder");
        fakeMedia.searchMode = 1;
        int sent = fakeMedia.searches;
        before = fakeMedia.browses;
        const auto refusedSearch = netmedia::Search(nas, L"0", L"rock", running);
        check(SUCCEEDED(refusedSearch.error) && refusedSearch.entries.size() == 1 && refusedSearch.entries[0].title == L"Rock & Roll" &&
                  fakeMedia.searches == sent + 1 && fakeMedia.browses == before + 5,
              "UPnP Search: a server that refuses the search is read folder by folder, the folder that cannot be read is skipped");
        fakeMedia.searchMode = 2;
        sent = fakeMedia.searches;
        const auto crawled = netmedia::Search(nas, L"0", L"song", running);
        const auto lost = netmedia::Search(nas, L"3", L"song", running);
        check(crawled.entries.size() == 2 && crawled.entries[0].title == L"Song A" && crawled.entries[1].title == L"Blue Song" &&
                  fakeMedia.searches == sent && FAILED(lost.error) && lost.message == L"No such object (701)",
              "UPnP Search: a server without search is read folder by folder; the folder where it starts must be readable");
        fakeMedia.searchMode = 3;
        const auto classless = netmedia::Search(nas, L"0", L"blue", running);
        check(classless.entries.size() == 2 && !classless.entries[0].folder && !classless.entries[1].folder &&
                  asked().second == net::WideToUtf8(blueGroup),
              "UPnP Search: no class filter when the server cannot apply it, and the folders it returns are left out");
        fakeMedia.searchMode = 0;

        const NetworkTree disk;
        const std::wstring diskRoot = disk.root.wstring();
        const netmedia::Server share = netmedia::ShareServer(diskRoot);
        const auto level = netmedia::Browse(share, diskRoot, running);
        check(SUCCEEDED(level.error) && level.entries.size() == 3 && level.entries[0].folder && level.entries[0].title == L"Albums" &&
                  level.entries[0].node == (disk.root / L"Albums").wstring() && level.entries[1].folder && level.entries[1].title == L"Empty" &&
                  !level.entries[2].folder && level.entries[2].title == L"Intro" && level.entries[2].url == (disk.root / L"Intro.mp3").wstring(),
              "Windows folder: subfolders first, media files without their extension, hidden and other files left out");
        const auto inner = netmedia::Browse(share, (disk.root / L"Albums").wstring(), running);
        const auto hollow = netmedia::Browse(share, (disk.root / L"Empty").wstring(), running);
        const auto absent = netmedia::Browse(share, (disk.root / L"Missing").wstring(), running);
        check(inner.entries.size() == 2 && inner.entries[0].folder && inner.entries[0].title == L"Blue" && inner.entries[1].title == L"first" &&
                  SUCCEEDED(hollow.error) && hollow.entries.empty() && absent.error == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND) &&
                  netmedia::ErrorText(absent) == TrFormat(L"This location cannot be read (error 0x%08lX).", 0x80070003ul),
              "Windows folder: a subfolder, an empty folder, a folder that does not exist");
        const auto blueFiles = netmedia::Search(share, diskRoot, L"BLUE", running);
        const auto albumFiles = netmedia::Search(share, diskRoot, L"albums", running);
        const auto both = netmedia::Search(share, diskRoot, L"albums blue", running);
        const auto introFiles = netmedia::Search(share, diskRoot, L"intro", running);
        check(blueFiles.entries.size() == 1 && blueFiles.entries[0].title == L"blue song" && blueFiles.entries[0].place == L"Blue" &&
                  blueFiles.entries[0].url == (disk.root / L"Albums" / L"Blue" / L"blue song.mp3").wstring() && albumFiles.entries.size() == 2 &&
                  albumFiles.entries[0].title == L"blue song" && albumFiles.entries[1].title == L"first" && albumFiles.entries[1].place == L"Albums" &&
                  both.entries.size() == 1 && both.entries[0].title == L"blue song" && introFiles.entries.size() == 1 &&
                  introFiles.entries[0].place == disk.root.filename().wstring(),
              "Windows search: every word in the path below the folder, any case, subfolders in natural order, the folder of each file");
        const auto lonely = netmedia::Search(share, diskRoot, L"maximus", running);
        const auto unseen = netmedia::Search(share, diskRoot, L"hidden", running);
        const auto text = netmedia::Search(share, diskRoot, L"zed", running);
        const auto nowhere = netmedia::Search(share, (disk.root / L"Missing").wstring(), L"x", running);
        check(lonely.entries.empty() && unseen.entries.empty() && text.entries.empty() && nowhere.error == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND),
              "Windows search: the name of the start folder, hidden files and other files do not match; a missing folder is an error");
        check(netmedia::Browse(share, diskRoot, cancelled).entries.empty() && netmedia::Search(share, diskRoot, L"blue", cancelled).entries.empty(),
              "Windows folders: nothing is listed once cancelled");
    }

    std::printf("[%s Media] LRC lyrics, titles, LRCLIB, links, playlists, radios, online services, subtitles, DLNA casting, "
                "network browsing and formats verified.\n",
                failures ? "FAIL" : "OK");
    return failures ? 1 : 0;
}

}

static int VerifyAutoEqCatalog() {
    MaximusConfig config{};
    config.sample_rate = 48000;
    config.max_block_frames = 1024; // completes the engine's 10 ms transition before the next preset
    config.output_mode = MAXIMUS_OUTPUT_SPEAKERS;
    config.profile = MAXIMUS_PROFILE_FIDELITY;
    config.true_peak_limit_db = -1;
    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> engine(maximus_create(&config), maximus_destroy);
    if (!engine) return 1;
    std::array<float, 2048> input{}, output{};
    for (size_t f = 0; f < input.size() / 2; ++f)
        input[2*f] = input[2*f+1] = 0.05f * std::sin(static_cast<float>(f) * 0.1f);
    size_t presets = 0, limited = 0, targets = 0;
    std::map<std::string, int> probes{{"Sony WH-1000XM5", -62}, {"Sennheiser HD 650", -61},
                                      {"Skullcandy Crusher Evo", -52}, {"Beats Studio Pro", -38}};
    const auto filters = pages::ReadAutoEqRows(IDR_HEADPHONE_PRESETS, [&](std::string_view name, std::string_view fields) {
        const auto tab = fields.find('\t');
        MaximusParametricEq eq{};
        maximus_autoeq::ImportReport report;
        if (tab == fields.npos || !maximus_autoeq::ImportEqualizerApo(pages::CatalogLines(fields.substr(tab + 1)), eq, &report) ||
            !report.preamp || report.ignored || !eq.enabled || maximus_set_parametric_eq(engine.get(), &eq) ||
            maximus_process_stereo_f32(engine.get(), input.data(), output.data(), config.max_block_frames) ||
            !std::ranges::all_of(output, [](float x) { return std::isfinite(x); }) ||
            std::none_of(output.begin() + 1536, output.end(), [](float x) { return std::abs(x) > 1e-6f; })) return false;
        if (auto known = probes.find(std::string(name)); known != probes.end()) {
            if (eq.preamp_tenths != known->second || eq.count != 10) return false;
            probes.erase(known);
        }
        limited += report.adjusted != 0;
        ++presets;
        return true;
    });
    const auto curves = pages::ReadAutoEqRows(IDR_AUTOEQ_TARGETS, [&](std::string_view name, std::string_view fields) {
        maximus_autoeq::Curve curve;
        maximus_autoeq::ParseReport report;
        if (!maximus_autoeq::ParseCurve(pages::CatalogLines(fields), curve, &report) || report.skipped) return false;
        if (name == "Harman over-ear 2018" && (curve.hz.front() != 20 || std::abs(curve.db.front() - 3.86) > 0.001)) return false;
        ++targets;
        return true;
    });
    const bool ok = !filters && !curves && probes.empty() && presets >= 9183 && targets == 58;
    std::printf("[%s Catalog] %zu presets rendered at 48 kHz (%zu limited); %zu target curves parsed.\n",
                ok ? "OK" : "FAIL", presets, limited, targets);
    return ok ? 0 : 1;
}

struct ProxyDialogProbe {
    bool found = false;
    bool valid = false;
};
ProxyDialogProbe* proxyDialogProbe = nullptr;

void CALLBACK ProbeProxyDialog(HWND, UINT, UINT_PTR, DWORD) {
    if (!proxyDialogProbe) return;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM data) -> BOOL {
        auto& probe = *reinterpret_cast<ProxyDialogProbe*>(data);
        if (!IsWindowVisible(window) || !GetDlgItem(window, IDC_PROXY_ENABLED)) return TRUE;
        probe.found = true;
        const HWND list = GetDlgItem(window, IDC_PROXY_LIST);
        wchar_t disclosure[512]{};
        GetDlgItemTextW(window, IDC_PROXY_DISCLOSURE, disclosure, ARRAYSIZE(disclosure));
        probe.valid = IsDlgButtonChecked(window, IDC_PROXY_ENABLED) == BST_UNCHECKED &&
                      ListView_GetItemCount(list) == static_cast<int>(proxy::Working().size()) &&
                      Header_GetItemCount(ListView_GetHeader(list)) == 4 &&
                      wcsstr(disclosure, L"free proxy") != nullptr &&
                      GetDlgItem(window, IDC_PROXY_REFRESH) && GetDlgItem(window, IDC_PROXY_CLEAR);
        EndDialog(window, IDOK);
        return FALSE;
    }, reinterpret_cast<LPARAM>(proxyDialogProbe));
}

int RunProxyDialog() {
    SetUiLanguage(L"en");
    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
    if (!InitCommonControlsEx(&controls)) return 1;
    proxy::SetEnabledForTests(false);
    ProxyDialogProbe probe;
    proxyDialogProbe = &probe;
    const UINT_PTR timer = SetTimer(nullptr, 0, 25, ProbeProxyDialog);
    const INT_PTR result = pages::ShowProxies(nullptr);
    if (timer) KillTimer(nullptr, timer);
    proxyDialogProbe = nullptr;
    proxy::SetEnabledForTests(std::nullopt);
    const bool ok = timer && probe.found && probe.valid && result == IDOK;
    std::printf("[%s Proxy dialog] opt-in, disclosure, four list columns and close verified.\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}

std::function<void(HWND)>* outputDialogScript = nullptr;
bool outputDialogRan = false;

// Runs the script once, inside the message loop of the open dialog (the script ends the dialog itself).
void CALLBACK ProbeOutputDialog(HWND, UINT, UINT_PTR, DWORD) {
    if (!outputDialogScript || outputDialogRan) return;
    HWND found = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM data) -> BOOL {
        if (!IsWindowVisible(window) || !GetDlgItem(window, IDC_OUT_BALANCE)) return TRUE;
        *reinterpret_cast<HWND*>(data) = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&found));
    if (!found) return;
    outputDialogRan = true;
    (*outputDialogScript)(found);
}

int RunOutputDialog() {
    SetUiLanguage(L"en");
    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES};
    if (!InitCommonControlsEx(&controls)) return 1;
    bool good = true;
    const auto check = [&](bool condition, const char* what) {
        if (!condition) std::printf("[FAIL Output options] %s\n", what);
        good = good && condition;
    };
    const auto same = [](const MaximusOutputOptions& a, const MaximusOutputOptions& b) {
        return maximus_eq::words(a) == maximus_eq::words(b);
    };
    const auto position = [](HWND dlg, int id) { return static_cast<int>(SendDlgItemMessageW(dlg, id, TBM_GETPOS, 0, 0)); };
    const auto text = [](HWND dlg, int id) {
        wchar_t value[64]{};
        GetDlgItemTextW(dlg, id, value, ARRAYSIZE(value));
        return std::wstring(value);
    };
    // A slider moved by the program does not notify its parent: do it as the control would.
    const auto move = [&](HWND dlg, int id, int value) {
        SendDlgItemMessageW(dlg, id, TBM_SETPOS, TRUE, value);
        SendMessageW(dlg, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, value), reinterpret_cast<LPARAM>(GetDlgItem(dlg, id)));
    };
    const auto byEffect = [](MaximusOutputOptions& options) {
        HKEY key = nullptr;
        LSTATUS status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
        if (status != ERROR_SUCCESS) return status;
        status = maximus_settings::ReadOutputOptions(key, options);
        RegCloseKey(key);
        return status;
    };
    const auto put = [](const void* data, DWORD bytes, DWORD type = REG_BINARY) {
        HKEY key = nullptr;
        LSTATUS status = RegCreateKeyExW(HKEY_LOCAL_MACHINE, maximus_settings::kKeyPath, 0, nullptr, 0,
                                         KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &key, nullptr);
        if (status != ERROR_SUCCESS) return status;
        status = RegSetValueExW(key, maximus_settings::kOutputOptionsValue, 0, type, static_cast<const BYTE*>(data), bytes);
        RegCloseKey(key);
        return status;
    };

    const bool ran = RunIsolated([&] {
        MaximusOutputOptions read{};
        check(maximus_studio::ReadOutputOptions(read) == ERROR_FILE_NOT_FOUND && same(read, maximus_output::defaults),
              "nothing stored: not found, and the neutral options");
        check(byEffect(read) == ERROR_SUCCESS && same(read, maximus_output::defaults),
              "the effect applies neutral options until some are published");
        MaximusOutputOptions mine = maximus_output::defaults;
        mine.balance = 30;
        mine.loudness = 40;
        mine.swap = 1;
        mine.ceiling_tenths = -60;
        check(maximus_studio::WriteOutputOptions(mine) == ERROR_SUCCESS, "saving with the effect installed succeeds");
        check(byEffect(read) == ERROR_SUCCESS && same(read, mine), "the effect reads the saved options");
        check(maximus_studio::ReadOutputOptions(read) == ERROR_SUCCESS && same(read, mine), "and so does the studio");

        // A damaged machine value is ignored by the studio, which falls back on the user's copy, and refused by the effect.
        const BYTE truncated[10] = {};
        put(truncated, sizeof(truncated));
        check(maximus_studio::ReadOutputOptions(read) == ERROR_SUCCESS && same(read, mine), "a value that is too short is ignored by the studio");
        check(byEffect(read) == ERROR_INVALID_DATA && same(read, maximus_output::defaults), "and refused by the effect");
        const DWORD number = 7;
        put(&number, sizeof(number), REG_DWORD);
        check(maximus_studio::ReadOutputOptions(read) == ERROR_SUCCESS && same(read, mine), "a value of another type is ignored by the studio");
        check(byEffect(read) != ERROR_SUCCESS, "and refused by the effect");
        MaximusOutputOptions edited = mine;
        edited.balance = 500;
        put(&edited, sizeof(edited));
        MaximusOutputOptions clamped = mine;
        clamped.balance = 100;
        check(maximus_studio::ReadOutputOptions(read) == ERROR_SUCCESS && same(read, clamped),
              "an out-of-range value is brought back to the nearest valid one by the studio");
        check(byEffect(read) == ERROR_INVALID_DATA, "while the effect refuses it");
        MaximusOutputOptions wrecked = maximus_output::defaults;
        wrecked.balance = -900;
        wrecked.mono = 5;
        wrecked.ceiling_tenths = 40;
        wrecked.reserved[1] = 3;
        check(maximus_studio::WriteOutputOptions(wrecked) == ERROR_SUCCESS && byEffect(read) == ERROR_SUCCESS &&
                  maximus_output::valid(read) && read.balance == -100 && read.mono == 1 && read.ceiling_tenths == -1,
              "a wrecked record is sanitized on the way, so the effect accepts it");
        check(maximus_studio::WriteOutputOptions(mine) == ERROR_SUCCESS, "the options are saved again");

        // The dialog. OK keeps what was changed; Cancel puts back what it opened with, even after a change was heard.
        std::function<void(HWND)> script;
        outputDialogScript = &script;
        const UINT_PTR timer = SetTimer(nullptr, 0, 25, ProbeOutputDialog);
        check(timer != 0, "the probe timer starts");
        const auto open = [&](std::function<void(HWND)> next) {
            script = std::move(next);
            outputDialogRan = false;
            const bool changed = pages::ShowOutputOptions(nullptr);
            check(outputDialogRan, "the dialog opened");
            return changed;
        };

        const bool kept = open([&](HWND dlg) {
            check(position(dlg, IDC_OUT_BALANCE) == 30 && position(dlg, IDC_OUT_LOUDNESS) == 40 && position(dlg, IDC_OUT_CEILING) == -60 &&
                      IsDlgButtonChecked(dlg, IDC_OUT_SWAP) == BST_CHECKED && IsDlgButtonChecked(dlg, IDC_OUT_MONO) == BST_UNCHECKED,
                  "the dialog shows the stored options");
            check(text(dlg, IDC_OUT_BALANCE_VALUE) == L"Right 30%" && text(dlg, IDC_OUT_LOUDNESS_VALUE) == L"40%" &&
                      text(dlg, IDC_OUT_CEILING_VALUE) == L"\u22126.0 dBTP",
                  "and their values in words");
            check(SendDlgItemMessageW(dlg, IDC_OUT_BALANCE, TBM_GETRANGEMIN, 0, 0) == -100 &&
                      SendDlgItemMessageW(dlg, IDC_OUT_BALANCE, TBM_GETRANGEMAX, 0, 0) == 100 &&
                      SendDlgItemMessageW(dlg, IDC_OUT_LOUDNESS, TBM_GETRANGEMAX, 0, 0) == 100 &&
                      SendDlgItemMessageW(dlg, IDC_OUT_CEILING, TBM_GETRANGEMIN, 0, 0) == -120 &&
                      SendDlgItemMessageW(dlg, IDC_OUT_CEILING, TBM_GETRANGEMAX, 0, 0) == -1,
                  "the sliders cover the limits of the options");
            move(dlg, IDC_OUT_BALANCE, -40);
            SendDlgItemMessageW(dlg, IDC_OUT_MONO, BM_CLICK, 0, 0);
            SendDlgItemMessageW(dlg, IDC_OUT_SWAP, BM_CLICK, 0, 0);
            check(text(dlg, IDC_OUT_BALANCE_VALUE) == L"Left 40%", "moving the balance updates its value");
            SendDlgItemMessageW(dlg, IDOK, BM_CLICK, 0, 0);
        });
        MaximusOutputOptions after = mine;
        after.balance = -40;
        after.mono = 1;
        after.swap = 0;
        check(kept && maximus_studio::ReadOutputOptions(read) == ERROR_SUCCESS && same(read, after) &&
                  byEffect(read) == ERROR_SUCCESS && same(read, after),
              "OK stores the changes for the studio and for the effect");

        const bool cancelled = open([&](HWND dlg) {
            move(dlg, IDC_OUT_LOUDNESS, 80);
            SendMessageW(dlg, WM_TIMER, 1, 0); // the pause after the change: it is stored and heard
            MaximusOutputOptions live{};
            check(byEffect(live) == ERROR_SUCCESS && live.loudness == 80, "a change is stored while the dialog is still open");
            SendDlgItemMessageW(dlg, IDCANCEL, BM_CLICK, 0, 0);
        });
        check(!cancelled && byEffect(read) == ERROR_SUCCESS && same(read, after), "Cancel stores the options the dialog opened with again");

        const bool reset = open([&](HWND dlg) {
            SendDlgItemMessageW(dlg, IDC_OUT_RESET, BM_CLICK, 0, 0);
            check(position(dlg, IDC_OUT_BALANCE) == 0 && position(dlg, IDC_OUT_LOUDNESS) == 0 &&
                      position(dlg, IDC_OUT_CEILING) == maximus_output::kDefaultCeilingTenths &&
                      IsDlgButtonChecked(dlg, IDC_OUT_MONO) == BST_UNCHECKED && IsDlgButtonChecked(dlg, IDC_OUT_SWAP) == BST_UNCHECKED &&
                      text(dlg, IDC_OUT_BALANCE_VALUE) == L"Center" && text(dlg, IDC_OUT_CEILING_VALUE) == L"\u22121.0 dBTP",
                  "Reset brings back the neutral options");
            SendDlgItemMessageW(dlg, IDOK, BM_CLICK, 0, 0);
        });
        check(reset && maximus_studio::ReadOutputOptions(read) == ERROR_SUCCESS && maximus_output::is_default(read),
              "OK after Reset stores the neutral options");
        if (timer) KillTimer(nullptr, timer);
        outputDialogScript = nullptr;
        return good;
    });
    const bool ok = ran && good;
    std::printf("[%s Output options] Stored for the studio and the effect, refused when damaged, dialog OK, Cancel and Reset.\n",
                ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && !wcscmp(argv[1], L"--autoeq-catalog")) return VerifyAutoEqCatalog();
    if (argc == 2 && !wcscmp(argv[1], L"--proxy-dialog")) return RunProxyDialog();
    if (argc == 2 && !wcscmp(argv[1], L"--output-dialog")) return RunOutputDialog();
    if (argc == 2 && !wcscmp(argv[1], L"--analysis")) return RunAnalysis();
    if (argc == 2 && !wcscmp(argv[1], L"--media")) return RunMedia();
    if (argc == 3 && !wcscmp(argv[1], L"--language")) {
        const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES};
        InitCommonControlsEx(&controls);
        return RunLanguage(argv[2]);
    }
    // The text checks below expect the English interface.
    SetUiLanguage(L"en");
    if (argc >= 3 && !wcscmp(argv[1], L"--gallery")) {
        std::wstring languages = L"en";
        bool shots = false;
        for (int i = 3; i < argc; ++i) {
            if (!wcscmp(argv[i], L"--shots")) shots = true;
            else languages = argv[i];
        }
        return RunGallery(argv[2], languages, shots) ? 0 : 1;
    }
    if (argc == 2 && !wcscmp(argv[1], L"--mixer-session")) {
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
        const int result = RunSessions();
        CoUninitialize();
        return result;
    }
    if (argc >= 3 && !wcscmp(argv[1], L"--iptv-live")) return RunIptvLive(argc - 2, argv + 2);
    if (argc >= 3 && !wcscmp(argv[1], L"--search-live")) return RunSearchLive(argc - 2, argv + 2);
    catalogUiOnly = argc == 2 && !wcscmp(argv[1], L"--autoeq-picker");
    const bool ok = RunIsolated([] {
        MaximusParametricEq eq{};
        eq.enabled = eq.count = 1;
        eq.filter[0] = {MAXIMUS_PEQ_PEAK, 100, 1000, -30, 0};
        return WriteParametricEq(eq) == ERROR_SUCCESS && Run();
    });
    if (catalogUiOnly) std::printf("[%s Auto EQ picker] Search, filter preview, Apply and target selection; isolated registry.\n", ok ? "OK" : "FAIL");
    else std::printf("[%s Studio] Named profile, recall, reset and bypass; isolated registry.\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}
