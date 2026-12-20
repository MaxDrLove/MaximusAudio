// Implementation of the Mixer page (see Mixer.h): a dialog hosted in the main studio window that lists the audio
// sessions of one output device and edits them through ISimpleAudioVolume / IChannelAudioVolume. All calls happen on
// the UI thread; a 125 ms timer polls the endpoint peak meter and master volume, since Core Audio sessions change
// outside the app (volume keys, other programs) and are not pushed to us.
#include "Mixer.h"
#include "StudioLayout.h"
#include "StudioPages.h"
#include "resource.h"
#include <commctrl.h>
#include <algorithm>
#include <cmath>

namespace maximus_studio {
namespace {
using Microsoft::WRL::ComPtr;
// Timer id for the peak meter. The three sliders and percent labels are parallel arrays: index 0 is the session
// volume, 1 the left trim, 2 the right trim.
constexpr UINT_PTR kMeterTimer = 1;
constexpr int kSliders[] = {IDC_SESSION_VOLUME, IDC_LEFT_TRIM, IDC_RIGHT_TRIM};
constexpr int kPercents[] = {IDC_SESSION_PERCENT, IDC_LEFT_PERCENT, IDC_RIGHT_PERCENT};

// Shows an action failure with its HRESULT in a status label, so denied or vanished sessions are visible to the user.
void Error(HWND dlg, int item, const wchar_t* action, HRESULT hr) {
    wchar_t text[160];
    swprintf_s(text, L"%s (0x%08lX).", action, static_cast<unsigned long>(hr));
    SetDlgItemTextW(dlg, item, text);
}

// The session behind the current list-box row, or null when nothing is selected. Rows and state.sessions stay in
// the same order, so the row index is also the vector index.
MixerSession* Selected(HWND dlg, MixerState& state) {
    const auto index = SendDlgItemMessageW(dlg, IDC_SESSIONS, LB_GETCURSEL, 0, 0);
    return index >= 0 && static_cast<size_t>(index) < state.sessions.size() ? &state.sessions[index] : nullptr;
}

// Display name fallback chain: system sounds, the name the app registered, then the executable file name, then the pid.
// A name starting with an at sign is an unresolved indirect resource string (for example from a DLL), so it is skipped.
std::wstring SessionName(IAudioSessionControl2* session) {
    if (session->IsSystemSoundsSession() == S_OK) return Tr(L"System sounds");
    LPWSTR raw = nullptr;
    const auto hr = session->GetDisplayName(&raw);
    std::wstring name = SUCCEEDED(hr) && raw && *raw != L'@' ? raw : L"";
    CoTaskMemFree(raw);
    if (!name.empty()) return name;
    DWORD pid = 0;
    if (FAILED(session->GetProcessId(&pid)) || !pid) return Tr(L"Unnamed session");
    if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[1024];
        DWORD length = ARRAYSIZE(path);
        if (QueryFullProcessImageNameW(process, 0, path, &length)) {
            const auto leaf = wcsrchr(path, L'\\');
            name = leaf ? leaf + 1 : path;
        }
        CloseHandle(process);
    }
    return name.empty() ? TrFormat(L"Process %lu", static_cast<unsigned long>(pid)) : name;
}

// Fills `session` from list entry `index`. Returns S_FALSE for an expired session (skip silently), an error for one
// that cannot be controlled, and S_OK otherwise. A missing per-channel interface is not an error (mono or surround).
HRESULT ReadSession(IAudioSessionEnumerator* list, int index, MixerSession& session) {
    ComPtr<IAudioSessionControl> base;
    HRESULT hr = list->GetSession(index, &base);
    if (SUCCEEDED(hr)) hr = base.As(&session.control);
    AudioSessionState status{};
    if (SUCCEEDED(hr)) hr = session.control->GetState(&status);
    if (FAILED(hr) || status == AudioSessionStateExpired) return FAILED(hr) ? hr : S_FALSE;
    LPWSTR id = nullptr;
    hr = session.control->GetSessionInstanceIdentifier(&id);
    if (SUCCEEDED(hr) && id) session.id = id;
    CoTaskMemFree(id);
    if (session.id.empty()) return FAILED(hr) ? hr : E_UNEXPECTED;
    session.name = SessionName(session.control.Get());
    hr = base.As(&session.volume);
    if (FAILED(hr)) return hr;
    hr = base.As(&session.stereo);
    return hr == E_NOINTERFACE ? S_OK : hr;
}

// Writes the percent label of slider `index`; a negative value clears it (control unavailable).
void Percent(HWND dlg, int index, int value) {
    wchar_t text[12]{};
    if (value >= 0) swprintf_s(text, L"%d %%", value);
    SetDlgItemTextW(dlg, kPercents[index], text);
}

// Refreshes sliders, mute box and hint text for the selected session (null clears the panel). Volumes are scalar
// floats 0..1, shown as 0..100 on the trackbars. The trims need exactly two channels, otherwise they are disabled.
void ShowSession(HWND dlg, MixerSession* session) {
    float gain = 0, channels[2]{};
    BOOL mute = FALSE;
    auto volume = session ? session->volume->GetMasterVolume(&gain) : S_FALSE;
    if (volume == S_OK) volume = session->volume->GetMute(&mute);
    UINT32 count = 0;
    auto stereo = session && session->stereo ? session->stereo->GetChannelCount(&count) : S_FALSE;
    if (stereo == S_OK && count == 2) stereo = session->stereo->GetAllVolumes(2, channels);
    const bool adjustable = volume == S_OK, pair = stereo == S_OK && count == 2;
    for (int i = 0; i < 3; ++i) {
        const bool available = i ? pair : adjustable;
        const int pos = available ? static_cast<int>(std::lround(100.f * (i ? channels[i - 1] : gain))) : 0;
        EnableWindow(GetDlgItem(dlg, kSliders[i]), available);
        SendDlgItemMessageW(dlg, kSliders[i], TBM_SETPOS, TRUE, pos);
        Percent(dlg, i, available ? pos : -1);
    }
    EnableWindow(GetDlgItem(dlg, IDC_MUTE), adjustable);
    EnableWindow(GetDlgItem(dlg, IDC_SESSION_RESET), adjustable);
    CheckDlgButton(dlg, IDC_MUTE, adjustable && mute ? BST_CHECKED : BST_UNCHECKED);
    if (FAILED(volume) || FAILED(stereo))
        Error(dlg, IDC_MIC_STATUS, Tr(L"Can't read session levels"), FAILED(volume) ? volume : stereo);
    else SetDlgItemTextW(dlg, IDC_MIC_STATUS, !session ? Tr(L"Select a playback session.") :
                          pair ? Tr(L"Changes apply live to this session only.") :
                          Tr(L"Per-channel control unavailable: a stereo session is required."));
}

// Master volume and mute of the selected output, re-read on every meter tick (volume keys, other apps).
// The slider is left alone while the user is dragging it (it holds the mouse capture) so it does not jump.
void ShowMaster(HWND dlg, MixerState& state) {
    float level = 0;
    BOOL mute = FALSE;
    HRESULT hr = state.endpoint ? state.endpoint->GetMasterVolumeLevelScalar(&level) : E_POINTER;
    if (SUCCEEDED(hr)) hr = state.endpoint->GetMute(&mute);
    const bool available = SUCCEEDED(hr);
    for (const int id : {IDC_MASTER_VOLUME, IDC_MASTER_PERCENT, IDC_MASTER_MUTE}) EnableWindow(GetDlgItem(dlg, id), available);
    const int pos = available ? static_cast<int>(std::lround(100.f * level)) : 0;
    const HWND slider = GetDlgItem(dlg, IDC_MASTER_VOLUME);
    if (GetCapture() != slider && SendMessageW(slider, TBM_GETPOS, 0, 0) != pos) SendMessageW(slider, TBM_SETPOS, TRUE, pos);
    wchar_t text[12]{};
    if (available) swprintf_s(text, L"%d %%", pos);
    SetDlgItemTextW(dlg, IDC_MASTER_PERCENT, text);
    if ((IsDlgButtonChecked(dlg, IDC_MASTER_MUTE) == BST_CHECKED) != (available && mute))
        CheckDlgButton(dlg, IDC_MASTER_MUTE, available && mute ? BST_CHECKED : BST_UNCHECKED);
}

// Stops polling and releases the meter so a hidden page costs nothing and no COM pointer outlives its device.
void StopMeter(HWND dlg, MixerState& state) {
    KillTimer(dlg, kMeterTimer);
    state.meter.Reset();
    SendDlgItemMessageW(dlg, IDC_PEAK, PBM_SETPOS, 0, 0);
}

// Copies the endpoint peak (0..1 scalar across all sessions) to the progress bar, only when the value changed to avoid
// needless repaints. A failure (device removed) stops the meter until the next refresh.
void ReadMeter(HWND dlg, MixerState& state) {
    if (!state.meter || !IsWindowVisible(dlg)) return;
    float peak = 0;
    const HRESULT hr = state.meter->GetPeakValue(&peak);
    if (FAILED(hr)) {
        StopMeter(dlg, state);
        Error(dlg, IDC_METER_STATUS, Tr(L"Metering stopped; refresh the output"), hr);
    } else {
        const long percent = std::lround(100.f * peak);
        if (percent != SendDlgItemMessageW(dlg, IDC_PEAK, PBM_GETPOS, 0, 0))
            SendDlgItemMessageW(dlg, IDC_PEAK, PBM_SETPOS, percent, 0);
    }
}

// Rebuilds everything that depends on the selected output: master volume, peak meter, and the session list. The
// previously selected session id is re-selected when it still exists. Each step reports its own failure in a status
// label and the rest of the page keeps working.
void LoadOutput(HWND dlg, MixerState& state) {
    StopMeter(dlg, state);
    state.endpoint.Reset();
    ShowMaster(dlg, state);
    SendDlgItemMessageW(dlg, IDC_SESSIONS, LB_RESETCONTENT, 0, 0);
    state.sessions.clear();
    ShowSession(dlg, nullptr);
    SetDlgItemTextW(dlg, IDC_METER_STATUS, Tr(L"No metering."));
    const auto index = SendDlgItemMessageW(dlg, IDC_INPUT, CB_GETCURSEL, 0, 0);
    if (index < 0 || static_cast<size_t>(index) >= state.outputs.size()) {
        SetDlgItemTextW(dlg, IDC_MIC_STATUS, Tr(L"No output selected or available."));
        return;
    }
    ComPtr<IMMDevice> device;
    HRESULT hr = OpenMixerOutput(state.outputs[index].id, device);
    if (FAILED(hr)) { Error(dlg, IDC_MIC_STATUS, Tr(L"Output unavailable"), hr); return; }
    if (SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_INPROC_SERVER, nullptr,
                                   reinterpret_cast<void**>(state.endpoint.GetAddressOf()))))
        ShowMaster(dlg, state);
    hr = device->Activate(__uuidof(IAudioMeterInformation), CLSCTX_INPROC_SERVER, nullptr,
                          reinterpret_cast<void**>(state.meter.GetAddressOf()));
    // 125 ms (8 Hz) is smooth enough for a peak bar without wasting CPU.
    if (SUCCEEDED(hr) && !SetTimer(dlg, kMeterTimer, 125, nullptr)) hr = E_FAIL;
    if (FAILED(hr)) {
        StopMeter(dlg, state);
        Error(dlg, IDC_METER_STATUS, Tr(L"Output peak unavailable"), hr);
    } else {
        SetDlgItemTextW(dlg, IDC_METER_STATUS, Tr(L"Peak of all sessions on this output."));
        ReadMeter(dlg, state);
    }
    ComPtr<IAudioSessionManager2> manager;
    ComPtr<IAudioSessionEnumerator> list;
    int count = 0;
    hr = device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_INPROC_SERVER, nullptr,
                          reinterpret_cast<void**>(manager.GetAddressOf()));
    if (SUCCEEDED(hr)) hr = manager->GetSessionEnumerator(&list);
    if (SUCCEEDED(hr)) hr = list->GetCount(&count);
    if (FAILED(hr)) { Error(dlg, IDC_MIC_STATUS, Tr(L"Can't read sessions"), hr); return; }
    // Sessions that failed (except expired ones, which return S_FALSE) are skipped and summarised in one message.
    HRESULT unavailable = S_OK;
    for (int i = 0; i < count; ++i) {
        MixerSession session;
        hr = ReadSession(list.Get(), i, session);
        if (FAILED(hr)) unavailable = hr;
        if (hr != S_OK) continue;
        const auto row = SendDlgItemMessageW(dlg, IDC_SESSIONS, LB_ADDSTRING, 0,
                                             reinterpret_cast<LPARAM>(session.name.c_str()));
        if (row < 0) { unavailable = E_OUTOFMEMORY; break; }
        if (session.id == state.selectedSession) SendDlgItemMessageW(dlg, IDC_SESSIONS, LB_SETCURSEL, row, 0);
        state.sessions.push_back(std::move(session));
    }
    ShowSession(dlg, Selected(dlg, state));
    if (FAILED(unavailable)) Error(dlg, IDC_MIC_STATUS, Tr(L"Some sessions are unavailable"), unavailable);
    else if (state.sessions.empty())
        SetDlgItemTextW(dlg, IDC_MIC_STATUS, Tr(L"No sessions. Start playback, then click Refresh."));
}

// Re-enumerates the output devices and reloads the page, keeping the chosen device (or the default when none was
// chosen yet). Triggered by the Rescan button and by the studio refresh message (output or settings changed elsewhere).
void Refresh(HWND dlg, MixerState& state) {
    const auto old = SendDlgItemMessageW(dlg, IDC_INPUT, CB_GETCURSEL, 0, 0);
    const std::wstring keep = old >= 0 && static_cast<size_t>(old) < state.outputs.size() ? state.outputs[old].id : L"";
    state.outputs = EnumerateEndpoints();
    // Endpoints without an instance id cannot be opened by OpenMixerOutput, so they are not offered.
    std::erase_if(state.outputs, [](const Endpoint& e) { return e.instanceId.empty(); });
    SendDlgItemMessageW(dlg, IDC_INPUT, CB_RESETCONTENT, 0, 0);
    int selected = -1;
    for (const auto& output : state.outputs) {
        const auto label = output.isDefault ? TrFormat(L"%ls (default)", output.name.c_str()) : output.name;
        const auto row = SendDlgItemMessageW(dlg, IDC_INPUT, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (row < 0) {
            state.outputs.clear();
            SendDlgItemMessageW(dlg, IDC_INPUT, CB_RESETCONTENT, 0, 0);
            LoadOutput(dlg, state);
            Error(dlg, IDC_MIC_STATUS, Tr(L"Can't display outputs"), E_OUTOFMEMORY);
            return;
        }
        if (keep.empty() ? output.isDefault : output.id == keep) selected = static_cast<int>(row);
    }
    SendDlgItemMessageW(dlg, IDC_INPUT, CB_SETCURSEL, selected, 0);
    LoadOutput(dlg, state);
}

// Dialog procedure of the page. Message flow: init (slider ranges, shared preamp widgets), meter timer, hide/destroy
// cleanup, the shared preamp controls, endpoint master controls, then session controls (select, reset, mute,
// volume and trims). Returning FALSE lets the default dialog handling run.
INT_PTR CALLBACK MixerProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        for (const int slider : kSliders) SendDlgItemMessageW(dlg, slider, TBM_SETRANGE, FALSE, MAKELPARAM(0, 100));
        SendDlgItemMessageW(dlg, IDC_PEAK, PBM_SETRANGE32, 0, 100);
        SendDlgItemMessageW(dlg, IDC_MASTER_VOLUME, TBM_SETRANGE, FALSE, MAKELPARAM(0, 100));
        SendDlgItemMessageW(dlg, IDC_MASTER_VOLUME, TBM_SETPAGESIZE, 0, 10);
        pages::InitializePreamp(dlg);
        layout::Install(dlg, IDD_MIXER);
        return TRUE;
    }
    auto* state = reinterpret_cast<MixerState*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (!state) return FALSE;
    // Every tick refreshes the peak bar and, while the page is visible, the master volume and mute state.
    if (message == WM_TIMER && wParam == kMeterTimer) {
        ReadMeter(dlg, *state);
        if (IsWindowVisible(dlg)) ShowMaster(dlg, *state);
        return TRUE;
    }
    // Hiding the page or closing it releases the COM objects and the timer so nothing keeps polling in the background.
    if ((message == WM_SHOWWINDOW && !wParam) || message == WM_DESTROY) {
        StopMeter(dlg, *state);
        state->endpoint.Reset();
        state->sessions.clear();
        return FALSE;
    }
    if (pages::PreampMessage(dlg, message, wParam, lParam)) return TRUE;
    // Pressing Enter in the dialog must act like it did in the parent window, so forward it.
    if (message == WM_COMMAND && LOWORD(wParam) == IDOK) {
        SendMessageW(GetParent(dlg), WM_COMMAND, IDOK, 0);
        return TRUE;
    }
    const int id = LOWORD(wParam);
    if (message == WM_APP_REFRESH || (message == WM_COMMAND && id == IDC_RESCAN)) {
        Refresh(dlg, *state);
        return TRUE;
    }
    if (message == WM_COMMAND && id == IDC_INPUT && HIWORD(wParam) == CBN_SELCHANGE) {
        state->selectedSession.clear();
        LoadOutput(dlg, *state);
        return TRUE;
    }
    if (message != WM_COMMAND && message != WM_HSCROLL) return FALSE;
    const HWND master = GetDlgItem(dlg, IDC_MASTER_VOLUME);
    const bool masterMute = message == WM_COMMAND && id == IDC_MASTER_MUTE && HIWORD(wParam) == BN_CLICKED;
    // Slider drags send many scroll notifications; TB_ENDTRACK only signals the release, so it is ignored.
    if (masterMute || (message == WM_HSCROLL && reinterpret_cast<HWND>(lParam) == master)) {
        if (!state->endpoint || (!masterMute && LOWORD(wParam) == TB_ENDTRACK)) return TRUE;
        const int pos = static_cast<int>(SendMessageW(master, TBM_GETPOS, 0, 0));
        const HRESULT hr = masterMute ? state->endpoint->SetMute(IsDlgButtonChecked(dlg, IDC_MASTER_MUTE) == BST_CHECKED, nullptr)
                                      : state->endpoint->SetMasterVolumeLevelScalar(pos / 100.f, nullptr);
        if (FAILED(hr)) Error(dlg, IDC_METER_STATUS, Tr(L"Output volume change denied"), hr);
        ShowMaster(dlg, *state);
        return TRUE;
    }
    MixerSession* session = Selected(dlg, *state);
    if (message == WM_COMMAND && id == IDC_SESSIONS && HIWORD(wParam) == LBN_SELCHANGE) {
        state->selectedSession = session ? session->id : L"";
        ShowSession(dlg, session);
        return TRUE;
    }
    if (message == WM_COMMAND && id == IDC_SESSION_RESET && HIWORD(wParam) == BN_CLICKED) {
        // Reset means full volume, unmuted, and both channel trims back to 1.0.
        if (!session) return TRUE;
        HRESULT hr = session->volume->SetMasterVolume(1.f, nullptr);
        if (SUCCEEDED(hr)) hr = session->volume->SetMute(FALSE, nullptr);
        UINT32 count = 0;
        if (SUCCEEDED(hr) && session->stereo && SUCCEEDED(session->stereo->GetChannelCount(&count)))
            for (UINT32 channel = 0; SUCCEEDED(hr) && channel < count; ++channel)
                hr = session->stereo->SetChannelVolume(channel, 1.f, nullptr);
        if (FAILED(hr)) {
            LoadOutput(dlg, *state);
            Error(dlg, IDC_MIC_STATUS, Tr(L"Session change denied"), hr);
        } else ShowSession(dlg, session);
        return TRUE;
    }
    // Mute click or a scroll from one of the three session sliders. Expired sessions (the app closed) are detected
    // first and the list is rebuilt after any failure so stale rows disappear.
    const bool mute = message == WM_COMMAND && id == IDC_MUTE && HIWORD(wParam) == BN_CLICKED;
    if (!session || (!mute && (message != WM_HSCROLL || !lParam || LOWORD(wParam) == TB_ENDTRACK))) return FALSE;
    const int control = mute ? IDC_MUTE : GetDlgCtrlID(reinterpret_cast<HWND>(lParam));
    if (!mute && control != IDC_SESSION_VOLUME && control != IDC_LEFT_TRIM && control != IDC_RIGHT_TRIM) return FALSE;
    if (!IsWindowEnabled(GetDlgItem(dlg, control))) return TRUE;
    AudioSessionState status{};
    HRESULT hr = session->control->GetState(&status);
    if (SUCCEEDED(hr) && status == AudioSessionStateExpired) hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    if (SUCCEEDED(hr)) {
        if (mute) hr = session->volume->SetMute(IsDlgButtonChecked(dlg, IDC_MUTE) == BST_CHECKED, nullptr);
        else {
            const int pos = static_cast<int>(SendDlgItemMessageW(dlg, control, TBM_GETPOS, 0, 0));
            const int i = control == IDC_SESSION_VOLUME ? 0 : control == IDC_LEFT_TRIM ? 1 : 2;
            hr = i ? session->stereo->SetChannelVolume(i - 1, pos / 100.f, nullptr)
                   : session->volume->SetMasterVolume(pos / 100.f, nullptr);
            if (SUCCEEDED(hr)) Percent(dlg, i, pos);
        }
    }
    if (FAILED(hr)) {
        LoadOutput(dlg, *state);
        Error(dlg, IDC_MIC_STATUS, Tr(L"Session change denied"), hr);
    }
    return TRUE;
}
}

// Public entry point: the page is a modeless child dialog; `state` is handed to MixerProc through WM_INITDIALOG.
HWND CreateMixerPage(HWND parent, MixerState& state) {
    return CreateDialogParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_MIXER), parent, MixerProc,
                              reinterpret_cast<LPARAM>(&state));
}
}
