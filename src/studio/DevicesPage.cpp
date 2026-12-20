// Devices page of the studio: two copies of the same panel (IDD_MIC), Output on the left and Mic on the right, hosted in
// one container dialog (IDD_DEVICES). Each panel lists the active devices, shows the Windows volume and mute, the Maximus
// effect switch, the PnP id and the supported audio formats, and can make the device the Windows default.
// The list is rebuilt when the studio forwards WM_APP_REFRESH (a device change reported by the endpoint notifier).
// Everything runs on the UI thread.
#include "AudioDevices.h"
#include "StudioLayout.h"
#include "resource.h"
#include <commctrl.h>
#include <shellapi.h>
#include <cmath>
#include <algorithm>

namespace maximus_studio {
namespace {
// Slider changes are coalesced: one Windows volume write per timer tick (kVolumeTimer), flushed at once when the drag ends.
constexpr UINT_PTR kVolumeTimer = 2;
constexpr UINT kVolumeDelayMs = 50; // at most one Windows write every 50 ms while dragging

// The device picked in the combo box, or null when the list is empty. The combo index matches state.devices.
const Endpoint* Selected(HWND dlg, const DevicesState& state) {
    const auto index = SendDlgItemMessageW(dlg, IDC_INPUT, CB_GETCURSEL, 0, 0);
    return index >= 0 && static_cast<size_t>(index) < state.devices.size() ? &state.devices[index] : nullptr;
}

void Error(HWND dlg, const wchar_t* action, HRESULT hr) {
    SetDlgItemTextW(dlg, IDC_MIC_STATUS, TrFormat(L"%ls: Windows error 0x%08lX.", action, static_cast<unsigned long>(hr)).c_str());
}

// RAII guard that raises state.loading while the controls are being filled: the slider and check boxes then send
// notifications that must not be mistaken for a user change.
struct Loading {
    DevicesState& state;
    explicit Loading(DevicesState& s) : state(s) { state.loading = true; }
    ~Loading() { state.loading = false; }
    Loading(const Loading&) = delete;
    Loading& operator=(const Loading&) = delete;
};

int VolumePos(HWND dlg) { return static_cast<int>(SendDlgItemMessageW(dlg, IDC_VOLUME, TBM_GETPOS, 0, 0)); }

void ShowVolumeText(HWND dlg, int volume) {
    wchar_t text[8]{};
    swprintf_s(text, L"%d %%", volume);
    SetDlgItemTextW(dlg, IDC_VOLUME_VALUE, text);
}

void ShowVolume(HWND dlg, int volume) {
    SendDlgItemMessageW(dlg, IDC_VOLUME, TBM_SETPOS, TRUE, volume);
    ShowVolumeText(dlg, volume);
}

// Reads everything about the selected device and fills all controls of the panel (level, effect switch, status texts).
// The Maximus effect switch is only enabled when a Maximus path exists, the Windows enhancements are on, settings can
// be read and, for an output, the device has no Windows spatial format selected (which would bypass the effect chain).
void DisplayDevice(HWND dlg, DevicesState& state) {
    const Loading loading(state);
    KillTimer(dlg, kVolumeTimer);
    state.volumePending = false;
    const Endpoint* device = Selected(dlg, state);
    state.shownId = device ? device->id : L"";
    const auto hr = !device ? E_FAIL : state.input ? GetInputLevel(device->id, state.shown) : GetOutputLevel(device->id, state.shown);
    Settings settings;
    bool canSetEffect = device && device->hasMaximusPath() && !device->sysFxDisabled &&
                        ReadSettings(settings) == ERROR_SUCCESS;
    if (canSetEffect && !state.input) {
        const auto spatial = QuerySpatial(device->id);
        canSetEffect = spatial.available && spatial.defaultFormat.empty();
    }
    state.effectShown = canSetEffect && IsMaximusEnabled(settings, device->guid);
    EnableWindow(GetDlgItem(dlg, IDC_ENDPOINT_EFFECT), canSetEffect);
    CheckDlgButton(dlg, IDC_ENDPOINT_EFFECT, state.effectShown ? BST_CHECKED : BST_UNCHECKED);
    SetDlgItemTextW(dlg, IDC_PNP_ID, device ? device->instanceId.c_str() : L"");
    EnableWindow(GetDlgItem(dlg, IDC_WINDOWS_PROPERTIES), device != nullptr);
    EnableWindow(GetDlgItem(dlg, IDC_QUALITY), device != nullptr);
    SetDlgItemTextW(dlg, IDC_QUALITY_STATUS, L"");
    SetDlgItemTextW(dlg, IDC_PACK_STATUS, device ?
        TrFormat(L"Audio enhancements — Maximus pack: %ls", PackDescription(device->pack).c_str()).c_str() : L"");
    EnableWindow(GetDlgItem(dlg, IDC_DEFAULT_INPUT), device && !device->isDefault);
    for (int id : {IDC_VOLUME, IDC_VOLUME_VALUE, IDC_MUTE}) EnableWindow(GetDlgItem(dlg, id), SUCCEEDED(hr));
    if (FAILED(hr)) {
        SetDlgItemTextW(dlg, IDC_VOLUME_VALUE, L"");
        CheckDlgButton(dlg, IDC_MUTE, BST_UNCHECKED);
        if (device) Error(dlg, Tr(L"Reading the device level"), hr);
        else SetDlgItemTextW(dlg, IDC_MIC_STATUS, Tr(L"No active audio device with a present PnP instance."));
        return;
    }
    ShowVolume(dlg, static_cast<int>(std::lround(100.0f * state.shown.volume)));
    CheckDlgButton(dlg, IDC_MUTE, state.shown.muted ? BST_CHECKED : BST_UNCHECKED);
    SetDlgItemTextW(dlg, IDC_MIC_STATUS,
        device->pack.state == PackState::NotSelected && !device->maximusInstalled
            ? Tr(L"Windows offers Maximus Audio: click Windows audio properties and select it under Audio enhancements.") :
        !device->hasMaximusPath() ? Tr(L"No Maximus processing is set up here. Add this device with the installer (MaximusAudio.ps1 Install).") :
        device->sysFxDisabled ? Tr(L"Windows audio enhancements are turned off.") :
        !state.input ? (canSetEffect ? Tr(L"These controls apply only to the selected output.") :
                                     Tr(L"Maximus control unavailable: check Windows spatial sound and settings.")) :
        Tr(L"Capture EQ installed. Adjust it in the main window; spatial profiles don't process the mic."));
}

// No full re-read after success: it would move the slider while it is being dragged.
void ApplyVolume(HWND dlg, DevicesState& state, const Endpoint& device) {
    if (!IsWindowEnabled(GetDlgItem(dlg, IDC_VOLUME))) return;
    const int volume = VolumePos(dlg);
    if (volume == std::lround(100.0f * state.shown.volume)) return;
    const HRESULT hr = state.input ? SetInputVolume(device.id, volume * 0.01f) : SetOutputVolume(device.id, volume * 0.01f);
    if (SUCCEEDED(hr)) {
        state.shown.volume = volume * 0.01f;
        return;
    }
    DisplayDevice(dlg, state);
    Error(dlg, Tr(L"Changing the volume"), hr);
}

void ApplyMute(HWND dlg, DevicesState& state, const Endpoint& device) {
    const bool mute = IsDlgButtonChecked(dlg, IDC_MUTE) == BST_CHECKED;
    if (!IsWindowEnabled(GetDlgItem(dlg, IDC_MUTE)) || mute == state.shown.muted) return;
    const HRESULT hr = state.input ? SetInputMute(device.id, mute) : SetOutputMute(device.id, mute);
    DisplayDevice(dlg, state);
    if (FAILED(hr)) Error(dlg, Tr(L"Changing the mute state"), hr);
}

// Switches the Maximus effect on or off for the device (the check box); the display is re-read afterwards so it
// always shows what Windows and the registry really say.
void ApplyEffect(HWND dlg, DevicesState& state, const Endpoint& device) {
    const bool effect = IsDlgButtonChecked(dlg, IDC_ENDPOINT_EFFECT) == BST_CHECKED;
    if (!IsWindowEnabled(GetDlgItem(dlg, IDC_ENDPOINT_EFFECT)) || effect == state.effectShown) return;
    const HRESULT hr = HRESULT_FROM_WIN32(SetMaximusEnabled(device.guid, effect));
    DisplayDevice(dlg, state);
    if (FAILED(hr)) Error(dlg, Tr(L"Enabling Maximus Audio"), hr);
}

// Applies a pending volume change to the device that was shown when it was made.
void FlushVolume(HWND dlg, DevicesState& state) {
    KillTimer(dlg, kVolumeTimer);
    if (!state.volumePending) return;
    state.volumePending = false;
    const auto device = std::find_if(state.devices.begin(), state.devices.end(),
                                     [&](const Endpoint& d) { return d.id == state.shownId; });
    if (device != state.devices.end()) ApplyVolume(dlg, state, *device);
}

// Re-enumerates the devices and keeps the same device selected when it is still there (else the Windows default).
// Entries without a present PnP instance are dropped: they cannot be controlled.
void RefreshDevices(HWND dlg, DevicesState& state) {
    FlushVolume(dlg, state);
    const auto* previous = Selected(dlg, state);
    const std::wstring keep = previous ? previous->id : L"";
    state.devices = state.input ? EnumerateInputs() : EnumerateEndpoints();
    std::erase_if(state.devices, [](const Endpoint& device) { return device.instanceId.empty(); });
    SendDlgItemMessageW(dlg, IDC_INPUT, CB_RESETCONTENT, 0, 0);
    int current = -1, fallback = 0;
    for (size_t i = 0; i < state.devices.size(); ++i) {
        const auto& d = state.devices[i];
        const auto label = d.isDefault ? TrFormat(L"%ls (default)", d.name.c_str()) : d.name;
        SendDlgItemMessageW(dlg, IDC_INPUT, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (d.id == keep) current = static_cast<int>(i);
        if (d.isDefault) fallback = static_cast<int>(i);
    }
    SendDlgItemMessageW(dlg, IDC_INPUT, CB_SETCURSEL, current >= 0 ? current : fallback, 0);
    DisplayDevice(dlg, state);
}

// Dialog procedure of one panel (Output or Mic); the DevicesState arrives as the creation parameter and sits in DWLP_USER.
// Volume slider: WM_HSCROLL only updates the text and arms the timer, the write to Windows happens in FlushVolume.
INT_PTR CALLBACK DevicesProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        SendDlgItemMessageW(dlg, IDC_VOLUME, TBM_SETRANGE, FALSE, MAKELPARAM(0, 100));
        SendDlgItemMessageW(dlg, IDC_VOLUME, TBM_SETPAGESIZE, 0, 5);
        auto& state = *reinterpret_cast<DevicesState*>(lParam);
        if (state.input) {
            SetDlgItemTextW(dlg, IDC_ENDPOINT_EFFECT, Tr(L"Enable Maximus Audio on this mic"));
        } else {
            SetDlgItemTextW(dlg, IDC_MUTE, Tr(L"Mute this output"));
        }
        layout::Install(dlg, IDD_MIC);
        return TRUE;
    }
    if (message != WM_COMMAND && message != WM_HSCROLL && message != WM_APP_REFRESH && message != WM_TIMER &&
        message != WM_DESTROY) return FALSE;
    auto& state = *reinterpret_cast<DevicesState*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (message == WM_HSCROLL) {
        if (!lParam || GetDlgCtrlID(reinterpret_cast<HWND>(lParam)) != IDC_VOLUME) return FALSE;
        if (state.loading) return TRUE;
        ShowVolumeText(dlg, VolumePos(dlg));
        const bool waiting = state.volumePending;
        state.volumePending = true;
        if (LOWORD(wParam) == TB_ENDTRACK) FlushVolume(dlg, state);
        else if (!waiting) SetTimer(dlg, kVolumeTimer, kVolumeDelayMs, nullptr);
        return TRUE;
    }
    if (message == WM_DESTROY) {
        FlushVolume(dlg, state);
        return FALSE;
    }
    if (message == WM_TIMER) {
        if (wParam != kVolumeTimer) return FALSE;
        FlushVolume(dlg, state);
        return TRUE;
    }
    const int id = LOWORD(wParam);
    const int code = HIWORD(wParam);
    if (message == WM_APP_REFRESH || id == IDC_RESCAN) RefreshDevices(dlg, state);
    else if (id == IDC_INPUT && code == CBN_SELCHANGE) {
        FlushVolume(dlg, state);
        DisplayDevice(dlg, state);
    } else if (id == IDOK) FlushVolume(dlg, state);
    else if (id == IDC_MUTE || id == IDC_ENDPOINT_EFFECT) {
        FlushVolume(dlg, state);
        if (const Endpoint* device = Selected(dlg, state))
            (id == IDC_MUTE ? ApplyMute : ApplyEffect)(dlg, state, *device);
    } else if (id == IDC_QUALITY) {
        // Probing exclusive-mode formats can take a moment; it runs inline on the UI thread when the button is clicked.
        if (const auto* device = Selected(dlg, state))
            SetDlgItemTextW(dlg, IDC_QUALITY_STATUS, QualityText(InspectQuality(device->id)).c_str());
    } else if (id == IDC_WINDOWS_PROPERTIES || (id == IDC_DEFAULT_INPUT && RunningPackaged())) {
        if (const auto* device = Selected(dlg, state)) {
            const auto uri = L"ms-settings:sound-properties?endpointId=" + device->id;
            SHELLEXECUTEINFOW open{sizeof(open)};
            open.hwnd = dlg;
            open.lpVerb = L"open";
            open.lpFile = uri.c_str();
            open.nShow = SW_SHOWNORMAL;
            if (!ShellExecuteExW(&open)) Error(dlg, Tr(L"Opening Windows properties"), HRESULT_FROM_WIN32(GetLastError()));
        }
    } else if (id == IDC_DEFAULT_INPUT) {
        const Endpoint* device = Selected(dlg, state);
        if (!device) return TRUE;
        FlushVolume(dlg, state);
        const auto hr = state.input ? SetDefaultInput(device->id) : SetDefaultOutput(device->id);
        RefreshDevices(dlg, state);
        if (FAILED(hr)) Error(dlg, Tr(L"Changing the default device"), hr);
    } else return FALSE;
    return TRUE;
}

// Container dialog: forwards the refresh message and OK (apply a pending volume) to both panels.
INT_PTR CALLBACK HubProc(HWND dlg, UINT message, WPARAM wParam, LPARAM) {
    if (message == WM_INITDIALOG) return TRUE;
    if (message != WM_APP_REFRESH && (message != WM_COMMAND || LOWORD(wParam) != IDOK)) return FALSE;
    for (const int id : {IDC_OUTPUT, IDC_MIC}) SendDlgItemMessageW(dlg, id, message, wParam, 0);
    return TRUE;
}
}

// Builds the page: the hub dialog plus an Output and a Mic panel placed side by side (x in dialog units).
// Both states must stay alive while the window exists.
HWND CreateDevicesPage(HWND parent, DevicesState& output, DevicesState& input) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    HWND hub = CreateDialogParamW(instance, MAKEINTRESOURCEW(IDD_DEVICES), parent, HubProc, 0);
    if (!hub) return nullptr;
    const struct { int id; DevicesState& state; int x; const wchar_t* title; wchar_t glyph; } parts[] = {
        {IDC_OUTPUT, output, 7, TrNoop(L"Output"), L'\uE7F5'}, {IDC_MIC, input, 235, TrNoop(L"Mic"), L'\uE720'}};
    for (const auto& part : parts) {
        HWND page = CreateDialogParamW(instance, MAKEINTRESOURCEW(IDD_MIC), hub, DevicesProc, reinterpret_cast<LPARAM>(&part.state));
        if (!page) {
            const DWORD error = GetLastError();
            DestroyWindow(hub);
            SetLastError(error);
            return nullptr;
        }
        SetWindowLongPtrW(page, GWLP_ID, part.id);
        TranslateDialog(page);
        if (RunningPackaged()) SetDlgItemTextW(page, IDC_DEFAULT_INPUT, Tr(L"Windows sound settings…"));
        SetDlgItemTextW(page, IDC_DEVICE_GROUP, (std::wstring(L"       ") + Tr(part.title)).c_str());
        const wchar_t glyph[] = {part.glyph, L'\0'};
        SetDlgItemTextW(page, IDC_GLYPH, glyph);
        RECT place{part.x, 0, 0, 0};
        MapDialogRect(hub, &place);
        SetWindowPos(page, nullptr, place.left, place.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    layout::Install(hub, IDD_DEVICES);
    return hub;
}
}
