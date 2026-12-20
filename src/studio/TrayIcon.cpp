#include "AudioDevices.h"
#include "Karaoke.h"
#include "StreamRelay.h"

#include "resource.h"

#include <objbase.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdint>

namespace maximus_studio {
namespace {

constexpr UINT kIconId = 1;
constexpr UINT_PTR kRefreshTimer = 1;
constexpr UINT_PTR kPromoteTimer = 2;
constexpr UINT_PTR kAddIconTimer = 3;
constexpr UINT_PTR kOpenTimer = 4;
constexpr UINT_PTR kHoverTimer = 5;
constexpr UINT_PTR kWatchTimer = 6;
constexpr UINT kHoverDelayMs = 450;
constexpr UINT kWatchMs = 120;
constexpr wchar_t kTitle[] = L"Maximus Audio";

enum MenuId : UINT {
    kMenuOpen = 5, // opens or reveals the studio without changing its page
    kMenuMaximus = 10,
    kMenuFormatFirst = 11,
    kMenuOff = 40,
    kMenuEffects = 50,
    kMenuModeFirst = 300,
    kMenuProfileFirst = 400,
    kMenuEqualizer = 500,
    kMenuOutputDown, kMenuOutputUp, kMenuOutputMute,
    kMenuInputDown, kMenuInputUp, kMenuInputMute,
    kMenuVisualFirst = 600,
    kMenuPlacementFirst = 640,
    kMenuVisualFull = 650,
    kMenuVisualOverlay = 651,
    kMenuLanguageFirst = 700, // one per language choice: Automatic, English, then one per catalog
    kMenuSettings = 900,
    kMenuQuit = 901,
    kMenuDynamicFirst = 2000,
};
constexpr UINT kVisualStyles = static_cast<UINT>(VisualizerStyle::Count);
constexpr UINT kPlacements = static_cast<UINT>(VisualizerPlacement::Count);
static_assert(kMenuVisualFirst + kVisualStyles <= kMenuPlacementFirst);
static_assert(kMenuPlacementFirst + kPlacements <= kMenuVisualFull);
static_assert(kMenuLanguageFirst + kMaxLanguageChoices <= kMenuSettings);
static_assert(kMenuModeFirst + kOutputModeCount <= kMenuProfileFirst);

struct PendingChange {
    bool active = false;
    std::wstring endpointGuid;
    std::wstring label;
    bool enableSpatialOnSuccess = false;
    bool restoreSpatialOnFailure = false;
};

struct TrayState {
    HINSTANCE instance = nullptr;
    HWND window = nullptr;
    HWND studio = nullptr;
    bool quitting = false;
    bool menuOpen = false;
    HICON icon = nullptr;
    UINT taskbarCreated = 0;
    bool iconAdded = false;
    int addIconRetries = 0;
    int promoteRuns = 0;
    ULONGLONG menuClosedAt = 0;
    bool menuClosedOnIcon = false;
    bool previewShown = false;
    ULONGLONG ignoreSelectUntil = 0;
    std::vector<Endpoint> endpoints;
    Settings settings;
    LSTATUS settingsStatus = ERROR_SUCCESS;
    SpatialInfo spatial;
    std::wstring watchedEndpoint;
    PendingChange pending;
};

TrayState g_state;

NOTIFYICONDATAW IconData(UINT flags) {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = g_state.window;
    data.uID = kIconId;
    data.uFlags = flags;
    return data;
}

std::wstring TipText() {
    const Endpoint* endpoint = FindDefaultEndpoint(g_state.endpoints);
    if (!endpoint) return TrFormat(L"%ls — no audio output", kTitle);
    return TrFormat(L"%ls — %ls: %ls", kTitle, endpoint->name.c_str(),
                    SelectionLabel(CurrentSelection(*endpoint, g_state.settings, g_state.spatial)).c_str());
}

void LoadTrayIcon() {
    if (g_state.icon) DestroyIcon(g_state.icon);
    g_state.icon = static_cast<HICON>(LoadImageW(g_state.instance, MAKEINTRESOURCEW(IDI_MAXIMUS_AUDIO), IMAGE_ICON,
                                                 GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                                 LR_DEFAULTCOLOR));
}

// Without NIF_SHOWTIP, Windows sends NIN_POPUPOPEN/NIN_POPUPCLOSE: the visualizer preview replaces the tooltip.
bool AddIcon() {
    NOTIFYICONDATAW data = IconData(NIF_MESSAGE | NIF_ICON | NIF_TIP);
    data.uCallbackMessage = WM_APP_TRAY;
    data.hIcon = g_state.icon;
    wcsncpy_s(data.szTip, TipText().c_str(), _TRUNCATE);
    if (!Shell_NotifyIconW(NIM_ADD, &data)) {
        Shell_NotifyIconW(NIM_DELETE, &data);
        if (!Shell_NotifyIconW(NIM_ADD, &data)) return false;
    }
    data.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &data);
    g_state.iconAdded = true;
    return true;
}

void DeleteIcon() {
    NOTIFYICONDATAW data = IconData(0);
    Shell_NotifyIconW(NIM_DELETE, &data);
    g_state.iconAdded = false;
}

void UpdateTip() {
    if (!g_state.iconAdded) return;
    NOTIFYICONDATAW data = IconData(NIF_TIP);
    wcsncpy_s(data.szTip, TipText().c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void ShowBalloon(const std::wstring& title, const std::wstring& text, DWORD icon = NIIF_WARNING) {
    if (!g_state.iconAdded) return;
    NOTIFYICONDATAW data = IconData(NIF_INFO);
    wcsncpy_s(data.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(data.szInfo, text.c_str(), _TRUNCATE);
    data.dwInfoFlags = icon;
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

bool IconRect(RECT& rect) {
    NOTIFYICONIDENTIFIER icon{sizeof(icon)};
    icon.hWnd = g_state.window;
    icon.uID = kIconId;
    return g_state.iconAdded && SUCCEEDED(Shell_NotifyIconGetRect(&icon, &rect));
}

bool CursorOnIcon() {
    RECT rect{};
    POINT cursor{};
    return IconRect(rect) && GetCursorPos(&cursor) && PtInRect(&rect, cursor);
}

void HidePreview() {
    KillTimer(g_state.window, kHoverTimer);
    KillTimer(g_state.window, kWatchTimer);
    if (g_state.previewShown) HideVisualizerPreview();
    g_state.previewShown = false;
}

void ShowPreview() {
    RECT rect{};
    if (g_state.menuOpen || !IconRect(rect)) return;
    ShowVisualizerPreview(g_state.instance, rect, TipText());
    g_state.previewShown = true;
    SetTimer(g_state.window, kWatchTimer, kWatchMs, nullptr);
}

void Refresh() {
    g_state.endpoints = EnumerateEndpoints();
    g_state.settingsStatus = ReadSettings(g_state.settings);
    const Endpoint* endpoint = FindDefaultEndpoint(g_state.endpoints);
    g_state.spatial = endpoint ? QuerySpatial(endpoint->id) : SpatialInfo{};
    const std::wstring endpointId = endpoint ? endpoint->id : std::wstring();
    if (endpointId != g_state.watchedEndpoint) {
        WatchSpatialConfiguration(endpointId, g_state.window, WM_APP_REFRESH);
        g_state.watchedEndpoint = endpointId;
    }
    // Only one spatial sound at a time: a format chosen in Windows Settings turns Maximus 3D off, not the effects.
    if (endpoint && !g_state.pending.active && !g_state.spatial.defaultFormat.empty() && endpoint->hasMaximusPath() &&
        g_state.settingsStatus == ERROR_SUCCESS && IsSpatialEnabled(g_state.settings, endpoint->guid) &&
        SetSpatialEnabled(endpoint->guid, false) == ERROR_SUCCESS) {
        g_state.settingsStatus = ReadSettings(g_state.settings);
    }
    UpdateTip();
}

void BeginSpatial(const Endpoint& endpoint, const wchar_t* subtype, PendingChange change) {
    change.active = true;
    change.endpointGuid = endpoint.guid;
    g_state.pending = std::move(change);
    HWND window = g_state.window;
    const bool started = BeginSetSpatialFormat(endpoint.id, subtype, [window](int status) {
        PostMessageW(window, WM_APP_SPATIAL_DONE, static_cast<WPARAM>(status), 0);
    });
    if (!started) PostMessageW(window, WM_APP_SPATIAL_DONE, static_cast<WPARAM>(kSpatialCallFailed), 0);
}

void OnSpatialDone(int status) {
    const PendingChange change = std::move(g_state.pending);
    g_state.pending = PendingChange{};
    if (status == 0 && change.enableSpatialOnSuccess) {
        LSTATUS result = SetMaximusEnabled(change.endpointGuid, true);
        if (result == ERROR_SUCCESS) result = SetSpatialEnabled(change.endpointGuid, true);
        if (result != ERROR_SUCCESS) ShowBalloon(kTitle, SettingsErrorText(result));
    } else if (status != 0) {
        if (change.restoreSpatialOnFailure) SetSpatialEnabled(change.endpointGuid, true);
        ShowBalloon(Tr(L"Spatial sound not changed"), TrFormat(L"%ls: %ls.", change.label.c_str(), SpatialStatusText(status)));
    }
    Refresh();
    if (g_state.studio) SendMessageW(g_state.studio, WM_APP_REFRESH, 0, 0);
}

bool SelectMaximus(const Endpoint& endpoint) {
    const auto spatial = QuerySpatial(endpoint.id);
    if (!spatial.available) {
        ShowBalloon(kTitle, Tr(L"Windows spatial sound status is unavailable for this output."));
        return false;
    }
    if (!spatial.defaultFormat.empty()) {
        PendingChange change;
        change.label = L"Maximus 3D";
        change.enableSpatialOnSuccess = true;
        BeginSpatial(endpoint, kSpatialOff, std::move(change));
        return true;
    }
    LSTATUS result = SetMaximusEnabled(endpoint.guid, true);
    if (result == ERROR_SUCCESS) result = SetSpatialEnabled(endpoint.guid, true);
    if (result != ERROR_SUCCESS) ShowBalloon(kTitle, SettingsErrorText(result));
    Refresh();
    return false;
}

// Windows format or Off: Maximus 3D is turned off first (no double spatialization); the Maximus equalizer,
// preamp and limiter stay on. Windows then changes its format (asynchronous).
bool SelectWindowsFormat(const Endpoint& endpoint, const std::wstring& subtype, const std::wstring& label) {
    Settings settings;
    ReadSettings(settings);
    const bool wasSpatial = endpoint.hasMaximusPath() && IsSpatialEnabled(settings, endpoint.guid);
    if (wasSpatial) {
        const LSTATUS result = SetSpatialEnabled(endpoint.guid, false);
        if (result != ERROR_SUCCESS) {
            ShowBalloon(kTitle, SettingsErrorText(result));
            return false;
        }
    }
    const bool off = IsNullGuid(subtype);
    if (off && QuerySpatial(endpoint.id).defaultFormat.empty()) {
        Refresh();
        return false;
    }
    PendingChange change;
    change.label = label;
    change.restoreSpatialOnFailure = wasSpatial;
    BeginSpatial(endpoint, off ? kSpatialOff : subtype.c_str(), std::move(change));
    return true;
}

// Windows has no API to select the pack: the choice is made in "Audio enhancements".
void OpenEnhancements(const Endpoint& endpoint) {
    const auto uri = L"ms-settings:sound-properties?endpointId=" + endpoint.id;
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(g_state.window, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        ShowBalloon(kTitle, Tr(L"Unable to open the Windows properties of this output."));
    else
        ShowBalloon(kTitle, SpatialSetupHint(endpoint));
}

// Returns true when Windows finishes the change later (WM_APP_SPATIAL_DONE).
bool ApplySelection(SelectionKind kind, const std::wstring& subtype) {
    if (g_state.pending.active) return false;
    Refresh();
    const Endpoint* found = FindDefaultEndpoint(g_state.endpoints);
    if (!found) return false;
    const Endpoint endpoint = *found; // copy: Refresh replaces the list during the change
    switch (kind) {
    case SelectionKind::Maximus:
        switch (SpatialSetupFor(endpoint)) {
        case MaximusSpatialSetup::ChoosePack:
        case MaximusSpatialSetup::EnableEnhancements:
            OpenEnhancements(endpoint);
            return false;
        case MaximusSpatialSetup::NoPath:
            ShowBalloon(kTitle, SpatialSetupHint(endpoint));
            return false;
        case MaximusSpatialSetup::Ready:
            return SelectMaximus(endpoint);
        }
        return false;
    case SelectionKind::WindowsFormat:
        return !IsNullGuid(subtype) && SelectWindowsFormat(endpoint, subtype, SpatialFormatLabel(subtype));
    default:
        return SelectWindowsFormat(endpoint, kSpatialOff, Tr(L"Off"));
    }
}

void ShowStudio(UINT command = 0) {
    if (g_state.studio) {
        RevealStudio(g_state.studio);
        if (command && IsWindowEnabled(g_state.studio)) SendMessageW(g_state.studio, WM_COMMAND, command, 0);
    } else {
        if (RunStudio(g_state.instance, g_state.window, g_state.studio, command) == -1) {
            const DWORD error = GetLastError();
            ShowBalloon(kTitle, TrFormat(L"Unable to open the main window (error %lu).", error));
        }
        if (g_state.quitting) DestroyWindow(g_state.window);
        else {
            ReloadUiLanguage();
            UpdateTip();
        }
    }
}

// Studio navigation commands, including the Auto EQ view of Equalizer and the Output/Mic panes of Devices.
constexpr UINT kStudioPages[] = {IDD_SOUND,  IDD_SPATIAL, IDD_EFFECTS, IDD_VISUALIZER, IDD_MIXER,  IDD_DEVICES,
                                 IDD_PLAYER, IDD_KARAOKE, IDD_AUTOEQ, IDC_OUTPUT,  IDC_MIC};

bool IsStudioPage(UINT command) { return std::ranges::find(kStudioPages, command) != std::ranges::end(kStudioPages); }

UINT StudioPage(HWND studio) {
    for (const UINT page : kStudioPages) {
        HWND child = GetDlgItem(studio, static_cast<int>(page));
        if (child && IsWindowVisible(child)) {
            if (page == IDD_SOUND && IsDlgButtonChecked(child, IDC_EQ_AUTO_VIEW) == BST_CHECKED) return IDD_AUTOEQ;
            return page;
        }
    }
    return 0;
}

void ChangeLanguage(DWORD choice) {
    const std::wstring previous(CurrentUiLanguage());
    const LSTATUS result = SetLanguageChoice(choice);
    if (result != ERROR_SUCCESS) {
        ShowBalloon(kTitle, SettingsErrorText(result));
        return;
    }
    UpdateTip();
    if (!g_state.studio || CurrentUiLanguage() == previous) return;
    // The studio is rebuilt in the new language on the same page. EndDialog ends its modal loop as soon as this
    // message returns (the menu runs inside that loop); the main loop then reads WM_APP_SHOW_STUDIO, once
    // RunStudio has returned and g_state.studio is reset to null. A studio in the tray is not brought back: it opens
    // in the new language the next time.
    const bool inTray = !IsWindowVisible(g_state.studio);
    const UINT page = StudioPage(g_state.studio);
    EndDialog(g_state.studio, IDCANCEL);
    if (!inTray) PostMessageW(g_state.window, WM_APP_SHOW_STUDIO, page, 0);
}

struct MenuChoices {
    std::vector<Endpoint> outputs, inputs;
    std::vector<std::wstring> formats, scenes;
    UINT firstInput() const { return kMenuDynamicFirst + static_cast<UINT>(outputs.size()); }
    UINT firstScene() const { return firstInput() + static_cast<UINT>(inputs.size()); }
};

void ExecuteCommand(UINT command, const MenuChoices& choices) {
    const auto& endpoints = choices.outputs;
    const auto& formats = choices.formats;
    if (command == kMenuQuit) {
        PostMessageW(g_state.window, WM_CLOSE, 0, 0);
        return;
    }
    if (command == kMenuOpen) {
        ShowStudio();
        return;
    }
    if (command == kMenuSettings) {
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(g_state.studio, L"open", L"ms-settings:sound",
                                                    nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
            ShowBalloon(kTitle, Tr(L"Unable to open Windows sound settings."));
        return;
    }
    if (command >= kMenuLanguageFirst && command < kMenuLanguageFirst + LanguageChoiceCount()) {
        ChangeLanguage(command - kMenuLanguageFirst);
        return;
    }
    if (command == kMenuVisualFull) {
        ShowVisualizerFullScreen(g_state.instance);
        return;
    }
    if (command == kMenuVisualOverlay) {
        if (VisualizerOverlayVisible()) CloseVisualizerOverlay();
        else if (!ShowVisualizerOverlay(g_state.instance, g_state.window)) ShowBalloon(kTitle, Tr(L"Floating visualizer unavailable."));
        return;
    }
    if (command >= kMenuVisualFirst && command < kMenuVisualFirst + kVisualStyles) {
        SetVisualizerStyle(static_cast<VisualizerStyle>(command - kMenuVisualFirst));
        if (g_state.studio) PostMessageW(g_state.studio, WM_APP_REFRESH, 0, 0);
        return;
    }
    if (command >= kMenuPlacementFirst && command < kMenuPlacementFirst + kPlacements) {
        SetVisualizerPlacement(static_cast<VisualizerPlacement>(command - kMenuPlacementFirst));
        if (g_state.studio) PostMessageW(g_state.studio, WM_APP_REFRESH, 0, 0);
        return;
    }
    if (IsStudioPage(command)) {
        ShowStudio(command);
        return;
    }
    HWND sound = g_state.studio ? GetDlgItem(g_state.studio, IDD_SOUND) : nullptr;
    HWND spatialPage = g_state.studio ? GetDlgItem(g_state.studio, IDD_SPATIAL) : nullptr;
    if (command == kMenuEqualizer) {
        Composition scene;
        LSTATUS st = ReadComposition(scene);
        const bool enable = !scene.sound.eq.enabled;
        if (!st) st = SetEqualizerEnabled(enable);
        if (st) ShowBalloon(kTitle, SettingsErrorText(st));
        else if (sound) {
            CheckDlgButton(sound, IDC_EQ_ENABLED, enable ? BST_CHECKED : BST_UNCHECKED);
            SendMessageW(sound, WM_COMMAND, MAKEWPARAM(IDC_EQ_ENABLED, BN_CLICKED),
                         reinterpret_cast<LPARAM>(GetDlgItem(sound, IDC_EQ_ENABLED)));
        }
        return;
    }
    if (command == kMenuEffects) {
        const Endpoint* endpoint = FindDefaultEndpoint(endpoints);
        if (!endpoint) return;
        const LSTATUS result = SetMaximusEnabled(endpoint->guid, !IsMaximusEnabled(g_state.settings, endpoint->guid));
        if (result != ERROR_SUCCESS) ShowBalloon(kTitle, SettingsErrorText(result));
        Refresh();
        if (g_state.studio) SendMessageW(g_state.studio, WM_APP_REFRESH, 0, 0);
        return;
    }
    if (command >= kMenuModeFirst && command < kMenuModeFirst + kOutputModeCount) {
        const LSTATUS result = WriteOutputMode(command - kMenuModeFirst);
        if (result != ERROR_SUCCESS) ShowBalloon(kTitle, SettingsErrorText(result));
        else if (spatialPage) {
            SendDlgItemMessageW(spatialPage, IDC_MODE, CB_SETCURSEL, command - kMenuModeFirst, 0);
            SendMessageW(spatialPage, WM_APP_REFRESH, 0, 0); // the page shows the description of the new mode
        }
        Refresh();
        return;
    }
    if (command >= kMenuProfileFirst && command < kMenuProfileFirst + kProfileCount) {
        const LSTATUS result = WriteProfile(command - kMenuProfileFirst);
        if (result != ERROR_SUCCESS) ShowBalloon(kTitle, SettingsErrorText(result));
        else if (sound) SendDlgItemMessageW(sound, IDC_PROFILE, CB_SETCURSEL, command - kMenuProfileFirst, 0);
        Refresh();
        return;
    }
    if (command >= choices.firstScene() && command - choices.firstScene() < choices.scenes.size()) {
        const auto& name = choices.scenes[command - choices.firstScene()];
        if (sound) { // the studio converts the displayed name into the stored name (CompositionName)
            SetDlgItemTextW(sound, IDC_NAME, CompositionDisplayName(name).c_str());
            SendMessageW(sound, WM_COMMAND, IDC_RECALL, 0);
        } else {
            Composition scene;
            auto st = LoadComposition(name, scene);
            if (!st) st = ApplyComposition(scene);
            if (st) ShowBalloon(kTitle, SettingsErrorText(st));
        }
        Refresh();
        return;
    }
    if (command >= kMenuDynamicFirst && command < choices.firstScene()) {
        bool input = command >= choices.firstInput();
        const HRESULT hr = input ? SetDefaultInput(choices.inputs[command - choices.firstInput()].id)
                                 : SetDefaultOutput(endpoints[command - kMenuDynamicFirst].id);
        if (FAILED(hr))
            ShowBalloon(kTitle, TrFormat(L"Unable to change the default device (0x%08lX).", static_cast<unsigned long>(hr)));
        Refresh();
        return;
    }
    if (command >= kMenuOutputDown && command <= kMenuInputMute) {
        const bool input = command >= kMenuInputDown;
        const auto* device = FindDefaultEndpoint(input ? choices.inputs : endpoints);
        if (!device) return;
        InputLevel level;
        HRESULT hr = (input ? GetInputLevel : GetOutputLevel)(device->id, level);
        if (SUCCEEDED(hr)) {
            if (command == kMenuInputMute || command == kMenuOutputMute)
                hr = (input ? SetInputMute : SetOutputMute)(device->id, !level.muted);
            else {
                const float step = command == kMenuInputDown || command == kMenuOutputDown ? -0.05f : 0.05f;
                hr = (input ? SetInputVolume : SetOutputVolume)(device->id, std::clamp(level.volume + step, 0.f, 1.f));
            }
        }
        if (FAILED(hr))
            ShowBalloon(kTitle, TrFormat(L"Unable to adjust the device (0x%08lX).", static_cast<unsigned long>(hr)));
        else if (g_state.studio) SendMessageW(g_state.studio, WM_APP_REFRESH, 0, 0);
        return;
    }
    bool pending = false;
    if (command == kMenuMaximus) pending = ApplySelection(SelectionKind::Maximus, {});
    else if (command == kMenuOff) pending = ApplySelection(SelectionKind::Off, {});
    else if (command >= kMenuFormatFirst && command < kMenuFormatFirst + formats.size())
        pending = ApplySelection(SelectionKind::WindowsFormat, formats[command - kMenuFormatFirst]);
    else return;
    if (!pending && g_state.studio) SendMessageW(g_state.studio, WM_APP_REFRESH, 0, 0);
}

// Segoe MDL2 glyphs for the menu commands: premultiplied ARGB bitmaps, none in high contrast mode.
class MenuGlyphs {
public:
    MenuGlyphs() {
        HIGHCONTRASTW contrast{sizeof(contrast)};
        if (!SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) ||
            (contrast.dwFlags & HCF_HIGHCONTRASTON)) return;
        size_ = GetSystemMetrics(SM_CXSMICON);
        dc_ = CreateCompatibleDC(nullptr);
        font_ = CreateFontW(-MulDiv(size_, 7, 8), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
        if (!dc_ || !font_) return;
        previous_ = SelectObject(dc_, font_);
        SetTextColor(dc_, RGB(255, 255, 255));
        SetBkMode(dc_, TRANSPARENT);
    }
    ~MenuGlyphs() { Clear(); }
    MenuGlyphs(const MenuGlyphs&) = delete;
    MenuGlyphs& operator=(const MenuGlyphs&) = delete;

    void Item(HMENU menu, UINT flags, UINT_PTR id, const wchar_t* text, wchar_t glyph) {
        if (!AppendMenuW(menu, flags, id, text) || !previous_) return;
        HBITMAP bitmap = Render(glyph);
        if (!bitmap) return;
        bitmaps_.push_back(bitmap);
        MENUINFO style{sizeof(style)};
        style.fMask = MIM_STYLE;
        style.dwStyle = MNS_CHECKORBMP;
        SetMenuInfo(menu, &style);
        MENUITEMINFOW item{sizeof(item)};
        item.fMask = MIIM_BITMAP;
        item.hbmpItem = bitmap;
        SetMenuItemInfoW(menu, GetMenuItemCount(menu) - 1, TRUE, &item);
    }
    void Popup(HMENU menu, UINT flags, HMENU popup, const wchar_t* text, wchar_t glyph) {
        Item(menu, flags | MF_POPUP, reinterpret_cast<UINT_PTR>(popup), text, glyph);
    }
    // After DestroyMenu no item references the bitmaps any more.
    void Clear() {
        for (HBITMAP bitmap : bitmaps_) DeleteObject(bitmap);
        bitmaps_.clear();
        if (previous_) SelectObject(dc_, previous_);
        previous_ = nullptr;
        if (font_) DeleteObject(font_);
        font_ = nullptr;
        if (dc_) DeleteDC(dc_);
        dc_ = nullptr;
    }

private:
    HBITMAP Render(wchar_t glyph) const {
        BITMAPINFO info{{sizeof(BITMAPINFOHEADER), size_, -size_, 1, 32, BI_RGB}};
        void* bits = nullptr;
        HBITMAP bitmap = CreateDIBSection(dc_, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap) return nullptr;
        HGDIOBJ old = SelectObject(dc_, bitmap);
        RECT bounds{0, 0, size_, size_};
        FillRect(dc_, &bounds, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        DrawTextW(dc_, &glyph, 1, &bounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        GdiFlush();
        auto* pixel = static_cast<uint32_t*>(bits);
        for (int i = 0; i < size_ * size_; ++i) {
            const uint32_t alpha = pixel[i] & 255;
            pixel[i] = alpha << 24 | (kRed * alpha / 255) << 16 | (kGreen * alpha / 255) << 8 | kBlue * alpha / 255;
        }
        SelectObject(dc_, old);
        return bitmap;
    }
    static constexpr uint32_t kRed = 110, kGreen = 40, kBlue = 170;
    int size_ = 16;
    HDC dc_ = nullptr;
    HFONT font_ = nullptr;
    HGDIOBJ previous_ = nullptr;
    std::vector<HBITMAP> bitmaps_;
};

HMENU BuildChoiceMenu(UINT firstId, DWORD count, const wchar_t* (*label)(DWORD), DWORD current) {
    HMENU menu = CreatePopupMenu();
    for (DWORD index = 0; index < count; ++index) AppendMenuW(menu, MF_STRING, firstId + index, label(index));
    if (current < count) CheckMenuRadioItem(menu, firstId, firstId + count - 1, firstId + current, MF_BYCOMMAND);
    return menu;
}

HMENU DeviceMenu(const std::vector<Endpoint>& devices, UINT first, bool input, UINT busy, MenuGlyphs& glyphs) {
    HMENU menu = CreatePopupMenu();
    glyphs.Item(menu, MF_STRING, input ? IDC_MIC : IDC_OUTPUT, Tr(L"Device settings…"), L'\uE713');
    const auto* device = FindDefaultEndpoint(devices);
    InputLevel level;
    const bool available = device && SUCCEEDED((input ? GetInputLevel : GetOutputLevel)(device->id, level));
    const UINT flags = MF_STRING | (available ? 0u : MF_GRAYED);
    glyphs.Item(menu, flags, input ? kMenuInputDown : kMenuOutputDown, Tr(L"Volume −5%"), L'\uE993');
    glyphs.Item(menu, flags, input ? kMenuInputUp : kMenuOutputUp, Tr(L"Volume +5%"), L'\uE995');
    AppendMenuW(menu, flags | (available && level.muted ? MF_CHECKED : 0u), input ? kMenuInputMute : kMenuOutputMute,
                input ? Tr(L"Mute default microphone") : Tr(L"Mute default output"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (RunningPackaged()) {
        glyphs.Item(menu, MF_STRING, kMenuSettings, Tr(L"Windows sound settings…"), L'\uE713');
        return menu;
    }
    AppendMenuW(menu, MF_GRAYED, 0, devices.empty() ? Tr(L"No active devices") : Tr(L"Default device:"));
    for (UINT i = 0; i < devices.size(); ++i) {
        AppendMenuW(menu, MF_STRING | busy, first + i, devices[i].name.c_str());
        if (devices[i].isDefault) CheckMenuRadioItem(menu, first, first + i, first + i, MF_BYCOMMAND);
    }
    return menu;
}

void ShowMenu(POINT point) {
    if (g_state.menuOpen) return;
    HidePreview();
    KillTimer(g_state.window, kOpenTimer);
    if (g_state.studio && !IsWindowEnabled(g_state.studio)) {
        SetForegroundWindow(GetLastActivePopup(g_state.studio));
        return;
    }
    Refresh();
    MenuChoices choices{g_state.endpoints, EnumerateInputs(), {}, {}};
    const auto missingPnp = [](const Endpoint& e) { return e.instanceId.empty(); };
    std::erase_if(choices.outputs, missingPnp);
    std::erase_if(choices.inputs, missingPnp);
    auto& formats = choices.formats;
    const Endpoint* endpoint = FindDefaultEndpoint(choices.outputs);
    const UINT busy = g_state.pending.active ? MF_GRAYED : 0u;
    MenuGlyphs glyphs;
    HMENU menu = CreatePopupMenu();
    glyphs.Item(menu, MF_STRING, kMenuOpen, Tr(L"Open Maximus Audio…"), L'\uE8A7');
    SetMenuDefaultItem(menu, kMenuOpen, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    const UINT settingsFlags = g_state.settingsStatus == ERROR_SUCCESS ? 0u : MF_GRAYED;
    if (!endpoint) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, Tr(L"No active audio output"));
    } else {
        const Selection current = CurrentSelection(*endpoint, g_state.settings, g_state.spatial);
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, TrFormat(L"Spatial sound — %ls", endpoint->name.c_str()).c_str());
        const wchar_t* maximum = L"Maximus 3D";
        UINT maximusFlags = MF_STRING | busy;
        const auto setup = SpatialSetupFor(*endpoint);
        if (setup == MaximusSpatialSetup::ChoosePack) {
            maximum = Tr(L"Maximus 3D (choose in Audio enhancements…)");
        } else if (setup == MaximusSpatialSetup::NoPath) {
            maximum = Tr(L"Maximus 3D (not set up on this output)");
            maximusFlags |= MF_GRAYED;
        } else if (setup == MaximusSpatialSetup::EnableEnhancements) {
            maximum = Tr(L"Maximus 3D (audio enhancements off)");
        }
        AppendMenuW(menu, maximusFlags, kMenuMaximus, maximum);
        UINT checked = current.kind == SelectionKind::Maximus ? kMenuMaximus
                       : current.kind == SelectionKind::Off   ? kMenuOff
                                                              : 0u;
        for (const SpatialFormat& format : g_state.spatial.formats) {
            const UINT id = kMenuFormatFirst + static_cast<UINT>(formats.size());
            formats.push_back(format.subtype);
            AppendMenuW(menu, MF_STRING | busy, id, SpatialFormatLabel(format.subtype).c_str());
            if (current.kind == SelectionKind::WindowsFormat && SameGuid(current.format, format.subtype)) checked = id;
        }
        if (current.kind == SelectionKind::WindowsFormat && checked == 0) {
            const UINT id = kMenuFormatFirst + static_cast<UINT>(formats.size());
            formats.push_back(current.format);
            AppendMenuW(menu, MF_STRING | busy, id, SpatialFormatLabel(current.format).c_str());
            checked = id;
        }
        AppendMenuW(menu, MF_STRING | busy, kMenuOff, Tr(L"Off"));
        if (checked) CheckMenuRadioItem(menu, kMenuMaximus, kMenuOff, checked, MF_BYCOMMAND);
    }
    glyphs.Popup(menu, settingsFlags, BuildChoiceMenu(kMenuModeFirst, kOutputModeCount, OutputModeLabel, g_state.settings.outputMode),
                 Tr(L"Maximus 3D mode"), L'\uE7F6');
    glyphs.Item(menu, MF_STRING, IDD_SPATIAL, Tr(L"3D spatial sound…"), L'\uE909');
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    if (endpoint) {
        const bool ready = endpoint->hasMaximusPath() && !endpoint->sysFxDisabled && !settingsFlags;
        AppendMenuW(menu, MF_STRING | (ready ? 0u : MF_GRAYED) |
                              (ready && IsMaximusEnabled(g_state.settings, endpoint->guid) ? MF_CHECKED : 0u),
                    kMenuEffects, Tr(L"Maximus effects on this output"));
    }
    Composition scene;
    const bool readable = ReadComposition(scene) == ERROR_SUCCESS;
    AppendMenuW(menu, MF_STRING | (readable ? 0u : MF_GRAYED) | (readable && scene.sound.eq.enabled ? MF_CHECKED : 0u),
                kMenuEqualizer, Tr(L"Enable equalizer"));
    glyphs.Popup(menu, settingsFlags, BuildChoiceMenu(kMenuProfileFirst, kProfileCount, ProfileLabel, g_state.settings.profile),
                 Tr(L"Maximus profile"), L'\uE8D6');
    glyphs.Item(menu, MF_STRING, IDD_EFFECTS, Tr(L"Effects…"), L'\uE790');
    glyphs.Item(menu, MF_STRING, IDD_MIXER, Tr(L"Preamp and pitch…"), L'\uE9E9');
    HMENU scenes = CreatePopupMenu();
    glyphs.Item(scenes, MF_STRING, IDD_SOUND, Tr(L"Edit equalizer and custom profiles…"), L'\uE70F');
    const auto listed = ListCompositions(choices.scenes);
    if (listed) AppendMenuW(scenes, MF_GRAYED, 0, Tr(L"Unable to read custom profiles"));
    else for (UINT i = 0; i < choices.scenes.size(); ++i)
        AppendMenuW(scenes, MF_STRING | settingsFlags, choices.firstScene() + i, CompositionDisplayName(choices.scenes[i]).c_str());
    glyphs.Popup(menu, 0, scenes, Tr(L"Custom profiles"), L'\uE8F1');
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    HMENU devices = CreatePopupMenu();
    glyphs.Item(devices, MF_STRING, IDD_DEVICES, Tr(L"Outputs and microphones…"), L'\uE713');
    AppendMenuW(devices, MF_SEPARATOR, 0, nullptr);
    glyphs.Popup(devices, 0, DeviceMenu(choices.outputs, kMenuDynamicFirst, false, busy, glyphs), Tr(L"Output"), L'\uE767');
    glyphs.Popup(devices, 0, DeviceMenu(choices.inputs, choices.firstInput(), true, 0, glyphs), Tr(L"Mic"), L'\uE720');
    glyphs.Popup(menu, 0, devices, Tr(L"Devices"), L'\uE7F5');
    glyphs.Item(menu, MF_STRING, IDD_MIXER, Tr(L"App volume mixer…"), L'\uF4C3');
    glyphs.Item(menu, MF_STRING, IDD_PLAYER, Tr(L"Media player…"), L'\uE8B2');
    glyphs.Item(menu, MF_STRING, IDD_KARAOKE, Tr(L"Karaoke…"), L'\uE8D6');
    HMENU visual = CreatePopupMenu();
    glyphs.Item(visual, MF_STRING, kMenuVisualFull, Tr(L"Full screen\tDouble-click"), L'\uE740');
    AppendMenuW(visual, MF_STRING | (VisualizerOverlayVisible() ? MF_CHECKED : 0u), kMenuVisualOverlay, Tr(L"Always on top"));
    glyphs.Item(visual, MF_STRING, IDD_VISUALIZER, Tr(L"Colors and preview…"), L'\uE771');
    AppendMenuW(visual, MF_SEPARATOR, 0, nullptr);
    for (UINT i = 0; i < kVisualStyles; ++i)
        AppendMenuW(visual, MF_STRING, kMenuVisualFirst + i, VisualizerStyleLabel(static_cast<VisualizerStyle>(i)));
    CheckMenuRadioItem(visual, kMenuVisualFirst, kMenuVisualFirst + kVisualStyles - 1,
                       kMenuVisualFirst + static_cast<UINT>(CurrentVisualizerStyle()), MF_BYCOMMAND);
    AppendMenuW(visual, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(visual, MF_GRAYED, 0, Tr(L"Bar and line position"));
    const UINT placementFlags = VisualizerStyleUsesPlacement(CurrentVisualizerStyle()) ? 0 : MF_GRAYED;
    for (UINT i = 0; i < kPlacements; ++i)
        AppendMenuW(visual, MF_STRING | placementFlags, kMenuPlacementFirst + i,
                    VisualizerPlacementLabel(static_cast<VisualizerPlacement>(i)));
    CheckMenuRadioItem(visual, kMenuPlacementFirst, kMenuPlacementFirst + kPlacements - 1,
                       kMenuPlacementFirst + static_cast<UINT>(CurrentVisualizerPlacement()), MF_BYCOMMAND);
    glyphs.Popup(menu, 0, visual, Tr(L"Visualizer"), L'\uE9D9');
    glyphs.Popup(menu, 0, BuildChoiceMenu(kMenuLanguageFirst, LanguageChoiceCount(), LanguageLabel,
                                          CurrentLanguageChoice()),
                 Tr(L"Language"), L'\uE774');
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    glyphs.Item(menu, MF_STRING, kMenuSettings, Tr(L"Windows sound settings…"), L'\uE713');
    glyphs.Item(menu, MF_STRING, kMenuQuit, Tr(L"Exit"), L'\uE7E8');

    // The menu must not cover the icon: a second click on it would land on Exit.
    TPMPARAMS exclude{sizeof(exclude)};
    const bool excludeIcon = IconRect(exclude.rcExclude);

    HWND owner = g_state.studio ? g_state.studio : g_state.window;
    SetForegroundWindow(owner);
    const UINT align = GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    const UINT flags = TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_VERTICAL | align;
    g_state.menuOpen = true;
    const UINT command = static_cast<UINT>(TrackPopupMenuEx(menu, flags, point.x, point.y, owner,
                                                            excludeIcon ? &exclude : nullptr));
    g_state.menuOpen = false;
    POINT cursor{};
    g_state.menuClosedOnIcon =
        command == 0 && excludeIcon && GetCursorPos(&cursor) && PtInRect(&exclude.rcExclude, cursor);
    PostMessageW(owner, WM_NULL, 0, 0);
    DestroyMenu(menu);
    glyphs.Clear();
    g_state.menuClosedAt = GetTickCount64();
    if (command) ExecuteCommand(command, choices);
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == g_state.taskbarCreated && message != 0) {
        // Explorer restarted or the taskbar changed resolution: the icon must be recreated.
        LoadTrayIcon();
        g_state.iconAdded = false;
        if (!AddIcon()) SetTimer(window, kAddIconTimer, 2000, nullptr);
        return 0;
    }
    switch (message) {
    case WM_APP_TRAY:
        switch (LOWORD(lParam)) {
        case NIN_POPUPOPEN:
            ShowPreview();
            return 0;
        case NIN_POPUPCLOSE:
            HidePreview();
            return 0;
        case WM_MOUSEMOVE: // fallback if Explorer does not send NIN_POPUPOPEN: preview after the cursor rests briefly
            if (!g_state.previewShown && !g_state.menuOpen) SetTimer(window, kHoverTimer, kHoverDelayMs, nullptr);
            return 0;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
            HidePreview();
            return 0;
        case NIN_KEYSELECT:
            HidePreview();
            ShowStudio();
            return 0;
        case NIN_SELECT: {
            HidePreview();
            const ULONGLONG now = GetTickCount64();
            if (now >= g_state.ignoreSelectUntil && (!g_state.menuClosedOnIcon || now - g_state.menuClosedAt >= 500))
                SetTimer(window, kOpenTimer, GetDoubleClickTime(), nullptr);
            g_state.menuClosedOnIcon = false;
            return 0;
        }
        case WM_LBUTTONDBLCLK:
            KillTimer(window, kOpenTimer);
            HidePreview();
            g_state.ignoreSelectUntil = GetTickCount64() + GetDoubleClickTime();
            ShowVisualizerFullScreen(g_state.instance);
            return 0;
        case WM_CONTEXTMENU: {
            // The click on the icon that just closed the menu reaches us afterwards from Explorer: it must not reopen it.
            const bool closingClick = g_state.menuClosedOnIcon && GetTickCount64() - g_state.menuClosedAt < 500;
            g_state.menuClosedOnIcon = false;
            if (closingClick) return 0;
            POINT point{GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)};
            if (point.x == 0 && point.y == 0) GetCursorPos(&point);
            ShowMenu(point);
            return 0;
        }
        default:
            return 0;
        }
    case WM_APP_REFRESH:
        SetTimer(window, kRefreshTimer, 200, nullptr);
        return 0;
    case WM_APP_SHOW_STUDIO:
        ShowStudio(IsStudioPage(static_cast<UINT>(wParam)) ? static_cast<UINT>(wParam) : 0u);
        return 0;
    case WM_APP_STUDIO_HIDDEN:
        if (wParam) ShowBalloon(kTitle, Tr(L"Maximus Audio keeps running in the notification area. To quit it, right-click its icon and choose Exit."), NIIF_INFO);
        return 0;
    case WM_APP_LANGUAGE:
        ChangeLanguage(static_cast<DWORD>(wParam));
        return 0;
    case WM_APP_SPATIAL_DONE:
        OnSpatialDone(static_cast<int>(wParam));
        return 0;
    case WM_APP_SPATIAL_SELECT:
        return ApplySelection(static_cast<SelectionKind>(wParam),
                              lParam ? reinterpret_cast<const wchar_t*>(lParam) : L"") ? 1 : 0;
    case WM_TIMER:
        if (wParam == kRefreshTimer) {
            KillTimer(window, kRefreshTimer);
            Refresh();
            if (g_state.studio) SendMessageW(g_state.studio, WM_APP_REFRESH, 0, 0);
        } else if (wParam == kAddIconTimer) {
            if (g_state.iconAdded || AddIcon() || ++g_state.addIconRetries > 60) KillTimer(window, kAddIconTimer);
        } else if (wParam == kPromoteTimer) {
            // Explorer creates the icon's setting shortly after NIM_ADD: try at 3 s, then at 10 s after startup.
            if (g_state.iconAdded && PromoteNotifyIcon()) {
                DeleteIcon();
                AddIcon();
            }
            if (++g_state.promoteRuns >= 2) KillTimer(window, kPromoteTimer);
            else SetTimer(window, kPromoteTimer, 7000, nullptr);
        } else if (wParam == kOpenTimer) {
            KillTimer(window, kOpenTimer);
            ShowStudio();
        } else if (wParam == kHoverTimer) {
            KillTimer(window, kHoverTimer);
            if (CursorOnIcon()) ShowPreview();
        } else if (wParam == kWatchTimer && !CursorOnIcon()) {
            HidePreview();
        }
        return 0;
    case WM_CLOSE:
        if (g_state.studio) {
            g_state.quitting = true;
            HWND popup = GetLastActivePopup(g_state.studio);
            if (popup != g_state.studio) PostMessageW(popup, WM_CLOSE, 0, 0);
            EndDialog(g_state.studio, IDCANCEL);
        } else DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        KillTimer(window, kRefreshTimer);
        KillTimer(window, kAddIconTimer);
        KillTimer(window, kPromoteTimer);
        KillTimer(window, kOpenTimer);
        HidePreview();
        CloseVisualizer();
        DeleteIcon();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

} // namespace

int RunTray(HINSTANCE instance) {
    HANDLE mutex = CreateMutexW(nullptr, FALSE, kMutexName);
    const DWORD mutexError = GetLastError();
    // ERROR_ACCESS_DENIED: mutex created by an instance at another integrity level (launched as administrator).
    if ((mutex && mutexError == ERROR_ALREADY_EXISTS) || (!mutex && mutexError == ERROR_ACCESS_DENIED)) {
        if (HWND existing = FindWindowW(kWindowClass, nullptr)) {
            DWORD owner = 0;
            if (GetWindowThreadProcessId(existing, &owner)) AllowSetForegroundWindow(owner);
            PostMessageW(existing, WM_APP_SHOW_STUDIO, 0, 0);
        }
        if (mutex) CloseHandle(mutex);
        return 0;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) {
        if (mutex) CloseHandle(mutex);
        return 1;
    }
    g_state.instance = instance;
    g_state.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kWindowClass;
    windowClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_MAXIMUS_AUDIO));
    int exitCode = 1;
    if (RegisterClassExW(&windowClass)) {
        // Invisible top-level window (not HWND_MESSAGE): it receives TaskbarCreated.
        g_state.window = CreateWindowExW(WS_EX_TOOLWINDOW, kWindowClass, kTitle, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                                         instance, nullptr);
    }
    if (g_state.window) {
        ChangeWindowMessageFilterEx(g_state.window, g_state.taskbarCreated, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(g_state.window, WM_APP_REFRESH, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(g_state.window, WM_APP_SHOW_STUDIO, MSGFLT_ALLOW, nullptr);
        LoadTrayIcon();
        RestoreDefaultComposition();
        Refresh();
        StartEndpointNotifications(g_state.window, WM_APP_REFRESH);
        if (!AddIcon()) SetTimer(g_state.window, kAddIconTimer, 2000, nullptr);
        // The packaged (Store) app leaves the taskbar settings alone: Store policy 10.2.8 asks for supported methods and for
        // the user's consent to change the Windows experience.
        if (!RunningPackaged()) SetTimer(g_state.window, kPromoteTimer, 3000, nullptr);
        if (karaoke::AutoSearch()) karaoke::Start();
        if (LaunchedFromPackage()) PostMessageW(g_state.window, WM_APP_SHOW_STUDIO, 0, 0);

        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        exitCode = static_cast<int>(message.wParam);
    }
    karaoke::Shutdown();
    relay::Shutdown();
    StopEndpointNotifications();
    ShutdownWinRt();
    if (g_state.icon) DestroyIcon(g_state.icon);
    g_state = TrayState{};
    CoUninitialize();
    if (mutex) CloseHandle(mutex);
    return exitCode;
}

} // namespace maximus_studio
