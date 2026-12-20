// StudioWindow.cpp - the frame of the Maximus Audio studio: a tabbed dialog (IDD_STUDIO) that hosts one child
// dialog per page (Player, Equalizer, Spatial, Effects, Visualizer, Mixer, Devices, Karaoke).
// This file owns what is shared between pages: tab navigation, the header power button, the status line, autosave of
// the Default profile, window opacity, resize layout and the hide-to-tray behavior.
// Everything here runs on the UI thread of the modal dialog. Pages and the tray window talk to the frame only
// through window messages (WM_APP_*, see StudioPages.h); the per-page state lives in StudioState.
#include "StudioPages.h"
#include "StudioLayout.h"
#include "VideoPanel.h"
#include <dbt.h>
#include <dwmapi.h>
#include <cmath>

namespace maximus_studio::pages {
namespace {

// Autosave is debounced: every user change (Changed) restarts the timer, so the settings are applied once the user
// has paused for kAutoSaveDelayMs instead of on every step of a slider drag.
constexpr UINT_PTR kAutoSaveTimer = 1;
constexpr UINT kAutoSaveDelayMs = 300;
// Trailing rebuild of the window background after live resizing (see ResizeBackdrop).
constexpr UINT_PTR kBackdropTimer = 2;
constexpr UINT kBackdropDelayMs = 40;
// Posted (not sent) after a DPI, theme or system color change so that the relayout runs once Windows has finished
// resizing the child windows itself.
constexpr UINT WM_APP_RELAYOUT = WM_APP + 5;
// One tab: the dialog template id (it is also the child window id of the page), the short tab label and the longer
// page title. Both texts are translated when they are displayed.
struct Page { int id; const wchar_t* tab; const wchar_t* title; };
// Tab order of the studio. The Player is the first tab and the page shown when the window opens (see WM_INITDIALOG).
constexpr Page kPages[] = {
    {IDD_PLAYER, TrNoop(L"Player"), TrNoop(L"Media player")},
    {IDD_SOUND, TrNoop(L"Equalizer"), TrNoop(L"Equalizer")},
    {IDD_SPATIAL, TrNoop(L"Spatial"), TrNoop(L"3D spatial sound")},
    {IDD_EFFECTS, TrNoop(L"Effects"), TrNoop(L"Audio effects")},
    {IDD_VISUALIZER, TrNoop(L"Visualizer"), TrNoop(L"Visualizer and colors")},
    {IDD_MIXER, TrNoop(L"Mixer"), TrNoop(L"Volume mixer and preamp")},
    {IDD_DEVICES, TrNoop(L"Devices"), TrNoop(L"Outputs and microphones")},
    {IDD_KARAOKE, TrNoop(L"Karaoke"), TrNoop(L"Karaoke lyrics")}};
// One Segoe Fluent Icons glyph per entry of kPages, in the same order.
constexpr wchar_t kTabGlyphs[] = L"\uE768\uE9E9\uE909\uE790\uE9D9\uF4C3\uE7F5\uE720";
static_assert(std::size(kPages) + 1 == std::size(kTabGlyphs));

// Tooltip for the header power button. Its text is empty here and is filled in by ShowPower, because it names the
// current default output.
HWND AddPowerTip(HWND dlg) {
    HWND tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, CW_USEDEFAULT,
                               CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, dlg, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!tip) return nullptr;
    TTTOOLINFOW tool{};
    tool.cbSize = sizeof(tool);
    tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    tool.hwnd = dlg;
    tool.uId = reinterpret_cast<UINT_PTR>(GetDlgItem(dlg, IDC_POWER));
    tool.lpszText = const_cast<wchar_t*>(L"");
    SendMessageW(tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    return tip;
}

// Brings the power button (label, checked and enabled state) and its tooltip in line with the view. Each property is
// written only when it differs from what is shown, which avoids flicker on the frequent refreshes.
void ShowPower(HWND dlg, StudioState& state, const PowerView& view) {
    HWND button = GetDlgItem(dlg, IDC_POWER);
    wchar_t shown[64]{};
    GetWindowTextW(button, shown, ARRAYSIZE(shown));
    if (wcscmp(shown, view.text)) SetWindowTextW(button, view.text);
    CheckDlgButton(dlg, IDC_POWER, view.checked ? BST_CHECKED : BST_UNCHECKED);
    if ((IsWindowEnabled(button) != FALSE) != view.enabled) EnableWindow(button, view.enabled);
    if (!state.powerTip) return;
    const Endpoint& output = state.defaultOutput;
    const std::wstring help = output.guid.empty() ? std::wstring(Tr(L"No active audio output"))
                                                  : TrFormat(L"Turn Maximus Audio on or off for the default output: %ls", output.name.c_str());
    TTTOOLINFOW tool{};
    tool.cbSize = sizeof(tool);
    tool.uFlags = TTF_IDISHWND;
    tool.hwnd = dlg;
    tool.uId = reinterpret_cast<UINT_PTR>(button);
    tool.lpszText = const_cast<wchar_t*>(help.c_str());
    SendMessageW(state.powerTip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tool));
}

// `enumerate` looks for the default output again; otherwise only the settings are read.
void RefreshPower(HWND dlg, StudioState& state, bool enumerate) {
    if (!GetDlgItem(dlg, IDC_POWER)) return;
    if (enumerate) {
        const auto outputs = EnumerateEndpoints();
        const Endpoint* output = FindDefaultEndpoint(outputs);
        state.defaultOutput = output ? *output : Endpoint{};
    }
    const Endpoint& output = state.defaultOutput;
    Settings settings;
    state.powerOn = ReadSettings(settings) == ERROR_SUCCESS && MaximusOnFor(output, settings);
    PowerView view = PowerViewFor(!output.guid.empty(), state.powerOn);
    view.enabled = view.enabled && !state.spatialBusy;
    ShowPower(dlg, state, view);
}
}

// ---- Shared helpers declared in StudioPages.h: status line, shared state, change tracking, slider utilities ----

// Without an output the button is disabled and reads as off; otherwise it follows the Maximus state.
PowerView PowerViewFor(bool hasOutput, bool maximusOn) {
    const bool on = hasOutput && maximusOn;
    return {on ? Tr(L"Maximus on") : Tr(L"Maximus off"), on, hasOutput};
}

bool MaximusOnFor(const Endpoint& output, const Settings& settings) {
    return !output.guid.empty() && SpatialSetupFor(output) == MaximusSpatialSetup::Ready && IsMaximusEnabled(settings, output.guid);
}

// Writes the status line at the bottom of the studio. dlg may be any child: the text goes to the root window.
void Notice(HWND dlg, std::wstring_view text) {
    SetDlgItemTextW(GetAncestor(dlg, GA_ROOT), IDC_STATUS, std::wstring(text).c_str());
}

// The StudioState is kept in the DWLP_USER slot of the root dialog (set in WM_INITDIALOG), so any child page reaches
// it through its root ancestor. Returns null before the studio has initialized.
StudioState* StateOf(HWND window) {
    return reinterpret_cast<StudioState*>(GetWindowLongPtrW(GetAncestor(window, GA_ROOT), DWLP_USER));
}

// A page is a child of the root dialog whose window id is its dialog template id (assigned in SelectPage and CreatePages).
HWND PageOf(HWND window, int id) { return GetDlgItem(GetAncestor(window, GA_ROOT), id); }

// Marks the settings dirty and re-arms the autosave timer. Ignored while the program itself is filling controls
// (the Quiet guard), so only genuine user edits are saved.
void Changed(HWND page) {
    auto* state = StateOf(page);
    if (!state || state->quiet) return;
    state->dirty = true;
    SetTimer(GetAncestor(page, GA_ROOT), kAutoSaveTimer, kAutoSaveDelayMs, nullptr);
}

// Reports a failed action both in the status line and in a message box; the two most common Win32 errors get their
// own readable text, anything else shows the numeric code.
void Report(HWND dlg, const wchar_t* action, LSTATUS error) {
    const std::wstring text = error == ERROR_FILE_NOT_FOUND ? TrFormat(L"%ls: item not found.", action) :
                              error == ERROR_ACCESS_DENIED ? TrFormat(L"%ls: access denied.", action) :
                                                             TrFormat(L"%ls: Windows error %ld.", action, error);
    Notice(dlg, text);
    ShowBox(dlg, text, MB_OK | MB_ICONWARNING);
}

void AddItem(HWND dlg, int id, const wchar_t* label) {
    SendDlgItemMessageW(dlg, id, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
}

int Selected(HWND dlg, int id) { return static_cast<int>(SendDlgItemMessageW(dlg, id, CB_GETCURSEL, 0, 0)); }

// Sets the trackbar range; step is the page size (PageUp/PageDown and clicks in the channel).
void SetupSlider(HWND page, int id, int min, int max, int step) {
    SendDlgItemMessageW(page, id, TBM_SETRANGEMIN, FALSE, min);
    SendDlgItemMessageW(page, id, TBM_SETRANGEMAX, FALSE, max);
    SendDlgItemMessageW(page, id, TBM_SETPAGESIZE, 0, step);
    // The thumb is only repositioned when the position changes: without this pass through the bound, a 0 value in a
    // negative range would stay drawn on the left.
    SendDlgItemMessageW(page, id, TBM_SETPOS, TRUE, max);
}

int SliderPos(HWND page, int id) { return static_cast<int>(SendDlgItemMessageW(page, id, TBM_GETPOS, 0, 0)); }

int SliderOf(LPARAM lParam) { return lParam ? GetDlgCtrlID(reinterpret_cast<HWND>(lParam)) : 0; }

// Writes the value label next to a slider. A decibel or semitone value gets an explicit plus sign and a true minus
// sign (U+2212); zero has no sign; a percent value is formatted by the translation layer.
void ShowSliderValue(HWND dlg, const SoundSlider& slider, int v) {
    wchar_t text[16]{};
    const wchar_t* sign = v > 0 ? L"+" : v < 0 ? L"\u2212" : L"";
    if (slider.unit == Unit::Percent) {
        SetDlgItemTextW(dlg, slider.value, TrFormat(L"%d%%", v).c_str());
        return;
    }
    swprintf_s(text, slider.unit == Unit::Decibel ? L"%ls%d dB" : L"%ls%d", sign, std::abs(v));
    SetDlgItemTextW(dlg, slider.value, text);
}

// Pushes a composition into every page. The Quiet guard keeps these programmatic changes from being taken for user
// edits (which would trigger an autosave of what was just loaded).
void Display(HWND dlg, const Composition& scene) {
    const Quiet quiet(dlg);
    ShowPreamp(PageOf(dlg, IDD_MIXER), scene);
    ShowEffects(PageOf(dlg, IDD_EFFECTS), scene);
    ShowSpatial(PageOf(dlg, IDD_SPATIAL), scene);
    ShowSound(dlg, scene);
}

// All the pages of a composition; per-output lists (endpointsKnown = false) are left unchanged.
bool CollectAll(HWND root, Composition& scene) {
    return CollectSound(GetDlgItem(root, IDD_SOUND), scene) && CollectSpatial(GetDlgItem(root, IDD_SPATIAL), scene) &&
           CollectEffects(GetDlgItem(root, IDD_EFFECTS), scene) && CollectPreamp(GetDlgItem(root, IDD_MIXER), scene);
}

// Applies a composition and persists it as the Default profile. On failure the dirty flag is restored so the next
// autosave retries. A failure only in the profile copy is reported but not returned: the settings are already active.
LSTATUS Activate(HWND root, StudioState& state, const Composition& scene, std::wstring_view success) {
    KillTimer(root, kAutoSaveTimer);
    state.dirty = false;
    LSTATUS saved = ERROR_SUCCESS;
    const LSTATUS status = ApplyComposition(scene, &saved);
    if (status) {
        state.dirty = true;
        Notice(root, status == ERROR_ACCESS_DENIED ? std::wstring(Tr(L"Settings not saved: access denied.")) :
                                                     TrFormat(L"Settings not saved: Windows error %ld.", status));
        return status;
    }
    if (scene.endpointsKnown) RefreshPower(root, state, false); // a profile also carries the activation of each output
    if (saved) { // settings are active but not confirmed as saved: the copy failed
        Notice(root, saved == ERROR_ACCESS_DENIED
                         ? std::wstring(Tr(L"Settings applied, but the Default profile wasn’t saved: access denied."))
                         : TrFormat(L"Settings applied, but the Default profile wasn’t saved: Windows error %ld.", saved));
        return ERROR_SUCCESS;
    }
    HWND names = GetDlgItem(GetDlgItem(root, IDD_SOUND), IDC_NAME);
    const std::wstring shown = CompositionDisplayName(kDefaultComposition);
    if (SendMessageW(names, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(shown.c_str())) == CB_ERR)
        SendMessageW(names, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(shown.c_str()));
    Notice(root, success);
    return ERROR_SUCCESS;
}

// Autosave entry point (timer, page change, close). Without force nothing happens unless a change is pending; force
// is used for the Enter key and always applies.
void Commit(HWND root, StudioState& state, bool force) {
    KillTimer(root, kAutoSaveTimer);
    if (!force && !state.dirty) return;
    Composition scene;
    if (!CollectAll(root, scene)) return;
    Activate(root, state, scene, Tr(L"Settings saved automatically to the Default profile."));
}

// The studio is owned by the hidden tray window (registered class kWindowClass) when it was opened from the tray.
bool OwnedByTray(HWND studio) {
    wchar_t name[64]{};
    return GetClassNameW(GetWindow(studio, GW_OWNER), name, ARRAYSIZE(name)) && !wcscmp(name, kWindowClass);
}

namespace {

// The tab strip is divided evenly between the pages (sizes in 96-dpi units, scaled to the window DPI).
void SizeTabs(HWND dlg) {
    const UINT dpi = GetDpiForWindow(dlg);
    HWND tabs = GetDlgItem(dlg, IDC_SECTION);
    RECT r{};
    GetClientRect(tabs, &r);
    TabCtrl_SetItemSize(tabs, (r.right - MulDiv(10, dpi, 96)) / static_cast<int>(std::size(kPages)),
                        r.bottom - MulDiv(5, dpi, 96));
}

// DPI-dependent parts of the navigation: tab size and the page title font (16 pt, semibold, derived from the dialog
// font). The previous font is deleted only after the new one is installed, so no GDI object leaks across DPI changes.
void SizeNavigation(HWND dlg, StudioState& state) {
    SizeTabs(dlg);
    const UINT dpi = GetDpiForWindow(dlg);
    LOGFONTW face{};
    const auto base = reinterpret_cast<HFONT>(SendMessageW(dlg, WM_GETFONT, 0, 0));
    if (GetObjectW(base, sizeof(face), &face)) {
        face.lfHeight = -MulDiv(16, dpi, 72);
        face.lfWeight = FW_SEMIBOLD;
        if (HFONT font = CreateFontIndirectW(&face)) {
            SendDlgItemMessageW(dlg, IDC_PAGE_TITLE, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            if (state.heading) DeleteObject(state.heading);
            state.heading = font;
        }
    }
}

// Creates a modeless page dialog as a child of the studio frame.
HWND CreatePage(HWND dlg, int id, DLGPROC proc) {
    return CreateDialogParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(id), dlg, proc, 0);
}

// A page takes the rectangle of the invisible IDC_PAGE_HOST control, which the layout of the frame stretches.
void PlacePage(HWND dlg, HWND page, UINT flags) {
    RECT host{};
    GetWindowRect(GetDlgItem(dlg, IDC_PAGE_HOST), &host);
    MapWindowPoints(nullptr, dlg, reinterpret_cast<POINT*>(&host), 2);
    SetWindowPos(page, nullptr, host.left, host.top, host.right - host.left, host.bottom - host.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | flags);
}

// Hidden pages follow too, so that a page is right when it is shown.
void PlacePages(HWND dlg) {
    for (const Page& entry : kPages)
        if (HWND page = GetDlgItem(dlg, entry.id)) PlacePage(dlg, page, 0);
}

// A drag produces a size every few milliseconds: the background is rebuilt at most every kBackdropDelayMs, and once
// more when the size settles.
void ResizeBackdrop(HWND dlg, StudioState& state, bool settled) {
    const ULONGLONG now = GetTickCount64();
    if (!settled && now - state.backdropAt < kBackdropDelayMs) {
        state.backdropStale = true;
        SetTimer(dlg, kBackdropTimer, kBackdropDelayMs, nullptr);
        return;
    }
    KillTimer(dlg, kBackdropTimer);
    state.backdropAt = now;
    state.backdropStale = false;
    state.look.Resize(dlg);
}

// Switches to a page. The Visualizer, Player, Karaoke and Devices pages are created on first use; the other pages
// exist from startup (see CreatePages). If a page cannot be created the current one stays. Finally the status line
// gets the hint of the new page.
void SelectPage(HWND dlg, StudioState& state, int id) {
    HWND page = GetDlgItem(dlg, id);
    if (!page) {
        page = id == IDD_VISUALIZER ? CreatePage(dlg, id, VisualsProc) :
               id == IDD_PLAYER ? CreatePage(dlg, id, PlayerProc) :
               id == IDD_KARAOKE ? CreatePage(dlg, id, KaraokeProc) :
                                   CreateDevicesPage(dlg, state.output, state.input);
        if (!page) {
            Report(dlg, Tr(L"Opening section"), GetLastError());
            id = state.page;
            page = GetDlgItem(dlg, id);
        } else {
            SetWindowLongPtrW(page, GWLP_ID, id);
            TranslateDialog(page);
            state.look.Attach(page);
            PlacePages(dlg);
        }
    }
    if (state.page != id) ShowWindow(GetDlgItem(dlg, state.page), SW_HIDE);
    state.page = id;
    for (int i = 0; i < static_cast<int>(std::size(kPages)); ++i) {
        if (kPages[i].id == id) {
            TabCtrl_SetCurSel(GetDlgItem(dlg, IDC_SECTION), i);
            SetDlgItemTextW(dlg, IDC_PAGE_TITLE, Tr(kPages[i].title));
        }
    }
    PlacePage(dlg, page, SWP_SHOWWINDOW);
    RefreshPower(dlg, state, false);
    if (id == IDD_SPATIAL) RefreshSpatial(page);
    else if (id != IDD_SOUND && id != IDD_EFFECTS) SendMessageW(page, WM_APP_REFRESH, 0, 0);
    Notice(dlg, id == IDD_MIXER ? Tr(L"Volumes apply live; the preamp is saved to the Default profile.") :
                id == IDD_VISUALIZER ? Tr(L"Style, position and colors are saved instantly, outside profiles. Double-click the preview for full screen.") :
                id == IDD_DEVICES ? Tr(L"Each change applies immediately to the selected device.") :
                id == IDD_PLAYER ? Tr(L"Radio, TV, YouTube, SoundCloud, Twitch and your files; online services play in their official players.") :
                id == IDD_KARAOKE ? Tr(L"Lyrics follow the song playing in Windows or in the player. Double-click a line to resync.") :
                id == IDD_SPATIAL ? Tr(L"Spatial sound is independent of the Maximus equalizer and effects.") :
                id == IDD_SOUND ? EqViewHint(page) : Tr(L"Changes are saved automatically to the Default profile."));
}

// Opens the Devices page and puts the focus on its output or microphone list (part: IDC_OUTPUT or IDC_MIC).
void SelectDevice(HWND dlg, StudioState& state, int part) {
    SelectPage(dlg, state, IDD_DEVICES);
    if (HWND list = GetDlgItem(GetDlgItem(GetDlgItem(dlg, IDD_DEVICES), part), IDC_INPUT)) SetFocus(list);
}

// Creates the pages that must exist from the start, because CollectAll and Display read and fill their controls even
// when they are not visible.
bool CreatePages(HWND dlg, StudioState& state) {
    constexpr struct { int id; DLGPROC proc; } pages[] = {
        {IDD_SOUND, SoundProc}, {IDD_SPATIAL, SpatialProc}, {IDD_EFFECTS, EffectsProc}, {IDD_MIXER, nullptr}};
    for (const auto& entry : pages) {
        HWND page = entry.proc ? CreatePage(dlg, entry.id, entry.proc) : CreateMixerPage(dlg, state.mixer);
        if (!page) return false;
        SetWindowLongPtrW(page, GWLP_ID, entry.id);
        TranslateDialog(page);
        state.look.Attach(page);
    }
    PlacePages(dlg);
    return true;
}

// Closing a studio opened from the tray only hides it: playback, pages and settings stay as they are, and only the tray
// (Exit, language change) ends the dialog.
void HideToTray(HWND dlg, StudioState& state) {
    Commit(dlg, state, false);
    if (const HWND player = GetDlgItem(dlg, IDD_PLAYER)) SendMessageW(player, WM_APP_STUDIO_HIDDEN, 0, 0);
    ShowWindow(dlg, SW_HIDE);
    PostMessageW(GetWindow(dlg, GW_OWNER), WM_APP_STUDIO_HIDDEN, TakeTrayHint() ? 1 : 0, 0);
}

// The tray applies the whole setup (pack choice, enhancements) and answers nonzero when the change completes later;
// it then posts WM_APP_REFRESH. Without the tray as owner (tests) only the setting itself is written.
void SwitchMaximus(HWND dlg, StudioState& state) {
    if (state.defaultOutput.guid.empty() || state.spatialBusy) return;
    Commit(dlg, state, false);
    if (state.powerOn) {
        if (const LSTATUS status = SetMaximusEnabled(state.defaultOutput.guid, false)) Report(dlg, Tr(L"Disabling Maximus Audio"), status);
    } else if (OwnedByTray(dlg)) {
        state.spatialBusy = true;
        CheckDlgButton(dlg, IDC_POWER, BST_UNCHECKED); // the click toggled it; the tray's answer decides
        EnableWindow(GetDlgItem(dlg, IDC_POWER), FALSE);
        if (SendMessageW(GetWindow(dlg, GW_OWNER), WM_APP_SPATIAL_SELECT, static_cast<WPARAM>(SelectionKind::Maximus), 0)) return;
    } else if (const LSTATUS status = SetMaximusEnabled(state.defaultOutput.guid, true)) {
        Report(dlg, Tr(L"Enabling Maximus Audio"), status);
    }
    SendMessageW(dlg, WM_APP_REFRESH, 0, 0);
}

// Window procedure of the studio frame. WM_INITDIALOG receives the StudioState pointer and stores it in DWLP_USER;
// until then (and for closing) the messages that need the state are not handled. Page children report to it with
// the WM_APP_* messages of StudioPages.h.
INT_PTR CALLBACK StudioProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        TranslateDialog(dlg);
        auto& state = *reinterpret_cast<StudioState*>(lParam);
        state.active = dlg;
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
        DwmSetWindowAttribute(dlg, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
        SizeNavigation(dlg, state);
        HWND tabs = GetDlgItem(dlg, IDC_SECTION);
        for (int i = 0; i < static_cast<int>(std::size(kPages)); ++i) {
            TCITEMW item{};
            item.mask = TCIF_TEXT | TCIF_IMAGE;
            item.pszText = const_cast<wchar_t*>(Tr(kPages[i].tab)); // TCM_INSERTITEM copies the label.
            item.iImage = i;
            if (TabCtrl_InsertItem(tabs, i, &item) == -1) {
                Report(dlg, Tr(L"Creating tabs"), ERROR_NOT_ENOUGH_MEMORY);
                EndDialog(dlg, IDCANCEL);
                return TRUE;
            }
        }
        state.look.Attach(dlg);
        state.look.Refresh(dlg, kTabGlyphs);
        state.opacity = ReadOpacity();
        RefreshOpacity(dlg);
        layout::Install(dlg, IDD_STUDIO);
        state.powerTip = AddPowerTip(dlg);
        RefreshPower(dlg, state, true);
        if (!CreatePages(dlg, state)) {
            Report(dlg, Tr(L"Opening settings"), GetLastError());
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        // state.page starts on the Equalizer, which CreatePages built: it is the fallback if the Player cannot be created.
        SelectPage(dlg, state, IDD_PLAYER);
        InitializeSound(GetDlgItem(dlg, IDD_SOUND));
        if (state.initialCommand) PostMessageW(dlg, WM_COMMAND, state.initialCommand, 0);
        SetForegroundWindow(dlg);
        return TRUE;
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wParam) == IDCANCEL)) {
        auto* closing = reinterpret_cast<StudioState*>(GetWindowLongPtrW(dlg, DWLP_USER));
        if (closing && OwnedByTray(dlg)) HideToTray(dlg, *closing);
        else EndDialog(dlg, IDCANCEL);
        return TRUE;
    }
    auto* state = reinterpret_cast<StudioState*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (!state) return FALSE;
    switch (message) {
    // The minimum size is the template size of the pages, converted from a client size to a window size at the
    // current DPI (the frame has a border and title bar).
    case WM_GETMINMAXINFO:
        if (const layout::PageLayout* grid = layout::Find(dlg)) {
            const SIZE client = grid->MinimumSize();
            RECT frame{0, 0, client.cx, client.cy};
            AdjustWindowRectExForDpi(&frame, static_cast<DWORD>(GetWindowLongPtrW(dlg, GWL_STYLE)), FALSE,
                                     static_cast<DWORD>(GetWindowLongPtrW(dlg, GWL_EXSTYLE)), GetDpiForWindow(dlg));
            reinterpret_cast<MINMAXINFO*>(lParam)->ptMinTrackSize = {frame.right - frame.left, frame.bottom - frame.top};
            SetWindowLongPtrW(dlg, DWLP_MSGRESULT, 0);
            return TRUE;
        }
        return FALSE;
    // The layout subclass has already moved the controls; here the tabs, the page rectangles and the backdrop follow.
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED && layout::Find(dlg)) {
            SizeTabs(dlg);
            PlacePages(dlg);
            ResizeBackdrop(dlg, *state, false);
        }
        return FALSE;
    case WM_EXITSIZEMOVE:
        if (state->backdropStale) ResizeBackdrop(dlg, *state, true);
        return FALSE;
    // Coming back to the studio: the default output (or the spatial format) may have been changed in Windows meanwhile.
    case WM_ACTIVATE:
        if (LOWORD(wParam) != WA_INACTIVE && !state->spatialBusy) {
            RefreshPower(dlg, *state, true);
            if (state->page == IDD_SPATIAL) RefreshSpatial(GetDlgItem(dlg, IDD_SPATIAL));
        }
        return FALSE;
    // One handler for both timers: the backdrop timer rebuilds the background, the autosave timer saves.
    case WM_TIMER:
        if (wParam == kBackdropTimer) {
            ResizeBackdrop(dlg, *state, true);
            return TRUE;
        }
        if (wParam != kAutoSaveTimer) return FALSE;
        Commit(dlg, *state, false);
        return TRUE;
    case WM_DPICHANGED:
    case WM_SYSCOLORCHANGE:
    case WM_THEMECHANGED:
        PostMessageW(dlg, WM_APP_RELAYOUT, 0, 0); // PerMonitorV2 dialogs resize their children first.
        return FALSE;
    case WM_SETTINGCHANGE:
        if (wParam == SPI_SETHIGHCONTRAST) PostMessageW(dlg, WM_APP_RELAYOUT, 0, 0);
        return FALSE;
    case WM_APP_RELAYOUT: {
        RECT client{};
        GetClientRect(dlg, &client);
        if (layout::PageLayout* grid = layout::Find(dlg)) grid->Resize(client.right, client.bottom);
        SizeNavigation(dlg, *state);
        PlacePages(dlg);
        state->look.Refresh(dlg, kTabGlyphs);
        return TRUE;
    }
    // Only the arrival or removal of a volume (USB stick, disc) matters: the Player refreshes its drive list.
    case WM_DEVICECHANGE:
        if ((wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE) && lParam &&
            reinterpret_cast<const DEV_BROADCAST_HDR*>(lParam)->dbch_devicetype == DBT_DEVTYP_VOLUME)
            if (const HWND player = GetDlgItem(dlg, IDD_PLAYER)) PostMessageW(player, WM_APP_MEDIA_CHANGED, 0, 0);
        return FALSE;
    case WM_DESTROY:
        Commit(dlg, *state, false); // never loses a pending change, however the studio is closed
        if (state->heading) {
            DeleteObject(state->heading);
            state->heading = nullptr;
        }
        return FALSE;
    case WM_APP_REFRESH: // output, spatial format or settings changed outside the studio
        state->spatialBusy = false;
        RefreshPower(dlg, *state, true);
        if (state->page == IDD_SPATIAL) RefreshSpatial(GetDlgItem(dlg, IDD_SPATIAL));
        else if (state->page != IDD_SOUND && state->page != IDD_EFFECTS) SendDlgItemMessageW(dlg, state->page, WM_APP_REFRESH, 0, 0);
        return TRUE;
    case WM_APP_POWER_CHANGED:
        RefreshPower(dlg, *state, true);
        return TRUE;
    case WM_NOTIFY: {
        const auto* header = reinterpret_cast<const NMHDR*>(lParam);
        if (header->idFrom != IDC_SECTION || header->code != TCN_SELCHANGE) return FALSE;
        const auto index = TabCtrl_GetCurSel(GetDlgItem(dlg, IDC_SECTION));
        if (index >= 0 && index < static_cast<int>(std::size(kPages))) SelectPage(dlg, *state, kPages[index].id);
        return TRUE;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        if (std::any_of(std::begin(kPages), std::end(kPages), [id](const Page& p) { return p.id == id; })) {
            SelectPage(dlg, *state, id);
            SetFocus(GetDlgItem(dlg, IDC_SECTION));
        } else if (id == IDD_AUTOEQ) {
            SelectPage(dlg, *state, IDD_SOUND);
            SendDlgItemMessageW(GetDlgItem(dlg, IDD_SOUND), IDC_EQ_AUTO_VIEW, BM_CLICK, 0, 0);
            SetFocus(GetDlgItem(dlg, IDC_SECTION));
        } else if (id == IDC_OUTPUT || id == IDC_MIC) SelectDevice(dlg, *state, id);
        else if (id == IDC_SETTINGS) ShowSettings(dlg);
        else if (id == IDC_POWER) SwitchMaximus(dlg, *state);
        else if (id == IDOK) {
            // Enter: the visible page uses it first (link, search), otherwise save immediately without closing.
            const HWND page = GetDlgItem(dlg, state->page);
            if (!page || !IsChild(page, GetFocus()) || !SendMessageW(page, WM_APP_PAGE_ENTER, 0, 0)) Commit(dlg, *state, true);
        } else return FALSE;
        return TRUE;
    }
    default:
        return FALSE;
    }
}
}
}

namespace maximus_studio {

// Registers the common-control classes and the custom window classes used by the pages (equalizer graph, visualizer
// panel, video panel, room editor, AutoEQ graph). Must run before the studio dialog is created.
bool RegisterStudioClasses(HINSTANCE instance) {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES | ICC_PROGRESS_CLASS | ICC_TAB_CLASSES | ICC_LISTVIEW_CLASSES};
    return InitCommonControlsEx(&controls) && RegisterEqualizerControl(instance) && RegisterVisualizerPanel(instance) &&
           video::Register(instance) && RegisterRoomEditor(instance) && pages::RegisterAutoEqClass(instance);
}

// Runs the studio as a modal dialog. active publishes the window handle while the studio is open (so the tray can find
// it) and is cleared on return; command, if not zero, is posted as a WM_COMMAND once the dialog is ready (for example
// to open a given page). Returns the EndDialog result, or -1 when class registration fails.
INT_PTR RunStudio(HINSTANCE instance, HWND owner, HWND& active, UINT command) {
    if (!RegisterStudioClasses(instance)) return -1;
    pages::StudioState state{active, command};
    const auto result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_STUDIO), owner, pages::StudioProc,
                                        reinterpret_cast<LPARAM>(&state));
    active = nullptr;
    return result;
}

// Brings an existing studio to the front: restores it if minimized, shows it if it was hidden to the tray. The last
// active popup is activated so that a dialog open on top of the studio gets the focus instead of the blocked frame.
void RevealStudio(HWND studio) {
    if (IsIconic(studio)) ShowWindow(studio, SW_RESTORE);
    else if (!IsWindowVisible(studio)) ShowWindow(studio, SW_SHOW);
    SetForegroundWindow(GetLastActivePopup(studio));
}
}
