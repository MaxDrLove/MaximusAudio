#pragma once
// StudioPages.h - what the studio frame (StudioWindow.cpp) and its page dialogs share: the private window messages,
// the StudioState reached from any page, small control helpers (sliders, combo boxes, status line) and the entry
// points of each page (SoundProc, SpatialProc, PlayerProc and so on, each implemented in its own page file).
// All of it is UI-thread only. Pages follow a common pattern: Show* fills the controls from a Composition and
// Collect* reads them back, so the frame can load, save and apply a profile without knowing the controls.
#include "AudioDevices.h"
#include "Mixer.h"
#include "MaximusSettings.h"
#include "StudioLook.h"
#include "DialogLook.h"
#include "resource.h"
#include <commctrl.h>
#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::pages {

// Caption of the studio message boxes and the product name drawn by the dialog look.
inline constexpr wchar_t kTitle[] = L"Maximus Audio";
// Studio -> visible page (SendMessage): Enter pressed in one of its controls. A page that uses it (link playback,
// search) returns TRUE and sets DWLP_MSGRESULT to 1; otherwise the studio saves (IDOK).
inline constexpr UINT WM_APP_PAGE_ENTER = WM_APP + 20;
// Page -> studio (PostMessage to the studio window): Maximus was turned on or off for an output outside the header
// button (Devices page); the button follows.
inline constexpr UINT WM_APP_POWER_CHANGED = WM_APP + 40;

// The header button that turns Maximus Audio on or off for the default output.
struct PowerView {
    const wchar_t* text;
    bool checked;
    bool enabled;
};
PowerView PowerViewFor(bool hasOutput, bool maximusOn);
// On when the tray menu item "Maximus effects on this output" is checked: processing attached to the output,
// enhancements on and the output not switched off.
bool MaximusOnFor(const Endpoint& output, const Settings& settings);

// State of the one open studio window: it lives on the stack of RunStudio, the root dialog keeps its address in
// DWLP_USER and the pages reach it with StateOf. All of it belongs to the UI thread.
struct StudioState {
    // Reference to the caller's slot for the studio window handle (set while the studio is open, cleared on exit).
    HWND& active;
    UINT initialCommand;
    DevicesState output{};
    DevicesState input{.input = true};
    MixerState mixer;
    HFONT heading = nullptr;
    int page = IDD_SOUND;
    int quiet = 0; // > 0: controls are being filled by the program, nothing to save
    bool dirty = false;
    int opacity = 100;
    bool opaqueHold = false; // video shown in the studio: window stays opaque while it plays
    bool spatialBusy = false;
    Endpoint defaultOutput; // behind the power button; no guid: there is no output
    bool powerOn = false;   // what the button shows: Maximus is on for the default output
    HWND powerTip = nullptr;
    ULONGLONG backdropAt = 0; // last rebuild of the background; live resizing rebuilds it at a limited pace
    bool backdropStale = false;
    StudioLook look;
};

void Notice(HWND dlg, std::wstring_view text);
StudioState* StateOf(HWND window);
HWND PageOf(HWND window, int id);

// Scope guard for programmatic control updates: while one is alive, Changed ignores the notifications that filling a
// control produces, so loading a profile never marks the settings dirty. It nests (the counter is in StudioState).
struct Quiet {
    StudioState* state;
    explicit Quiet(HWND window) : state(StateOf(window)) { if (state) ++state->quiet; }
    ~Quiet() { if (state) --state->quiet; }
    Quiet(const Quiet&) = delete;
    Quiet& operator=(const Quiet&) = delete;
};

void Changed(HWND page); // user change: autosave after a short pause
void Report(HWND dlg, const wchar_t* action, LSTATUS error);
void AddItem(HWND dlg, int id, const wchar_t* label);
int Selected(HWND dlg, int id);

void SetupSlider(HWND page, int id, int min, int max, int step);
int SliderPos(HWND page, int id);
int SliderOf(LPARAM lParam); // slider moved (WM_HSCROLL), 0 for a scroll bar

// How a slider value is displayed next to the trackbar: whole decibels, whole semitones or a percentage.
enum class Unit { Decibel, Semitone, Percent };
// A trackbar of the sound pages: its control id, the id of the text control that shows its value, the integer range
// and page step, and the Maximus sound setting it edits (pointer to member, so one table drives show and collect).
struct SoundSlider {
    int id, value, min, max, step;
    int MaximusSoundSettings::* field;
    Unit unit;
};
void ShowSliderValue(HWND dlg, const SoundSlider& slider, int v);

// Looks a slider up by control id in a static table; null when the id is not one of its sliders.
template <size_t N>
const SoundSlider* FindSlider(const SoundSlider (&sliders)[N], int id) {
    const auto found = std::find_if(std::begin(sliders), std::end(sliders), [id](const SoundSlider& s) { return s.id == id; });
    return found == std::end(sliders) ? nullptr : found;
}

// Positions every slider of the table from the sound settings and refreshes its value text.
template <size_t N>
void ShowSliders(HWND dlg, const SoundSlider (&sliders)[N], const MaximusSoundSettings& sound) {
    for (const auto& slider : sliders) {
        SendDlgItemMessageW(dlg, slider.id, TBM_SETPOS, TRUE, sound.*slider.field);
        ShowSliderValue(dlg, slider, sound.*slider.field);
    }
}

// Whole-composition transfer, used by autosave and by profile loading. Display fills all the pages (without
// triggering autosave); CollectAll reads them back and fails when a page reports an invalid value; Activate applies and
// stores the scene and reports the outcome in the status line; Commit collects and activates when a change is pending
// (force: even if nothing changed).
void Display(HWND dlg, const Composition& scene);
bool CollectAll(HWND root, Composition& scene);
LSTATUS Activate(HWND root, StudioState& state, const Composition& scene, std::wstring_view success);
void Commit(HWND root, StudioState& state, bool force);

// Show* fills a page's controls from the composition; Collect* reads them back.
void ShowSound(HWND page, const Composition& scene);
bool CollectSound(HWND page, Composition& scene);
void InitializeSound(HWND page);
const wchar_t* EqViewHint(HWND page);
INT_PTR CALLBACK SoundProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam);

void ShowSpatial(HWND page, const Composition& scene);
bool CollectSpatial(HWND page, Composition& scene);
void RefreshSpatial(HWND page);
INT_PTR CALLBACK SpatialProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam);

void ShowEffects(HWND dlg, const Composition& scene);
bool CollectEffects(HWND dlg, Composition& scene);
INT_PTR CALLBACK EffectsProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam);

// Preamp, tubes, latency and pitch, inside the Mixer page (PreampControls.cpp); dlg: the IDD_MIXER dialog.
void InitializePreamp(HWND dlg);
void ShowPreamp(HWND dlg, const Composition& scene);
bool CollectPreamp(HWND dlg, Composition& scene);
bool PreampMessage(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam);

// Visualizer page; its full screen and overlay controls call ShowVisualizerWindow below.
INT_PTR CALLBACK VisualsProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam);
// IDC_VIS_FULL button (full screen) or IDC_VIS_OVERLAY checkbox (floating always-on-top view) of page dlg.
void ShowVisualizerWindow(HWND dlg, int id);

INT_PTR CALLBACK PlayerProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam);
// Studio -> Player: a drive or removable media was plugged in or removed (WM_DEVICECHANGE).
inline constexpr UINT WM_APP_MEDIA_CHANGED = WM_APP + 24;

// Karaoke lyrics page.
INT_PTR CALLBACK KaraokeProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam);
// AutoEQ headphone correction: its window class must be registered before the dialog is created; the chooser lets the
// user pick a headphone preset for a parametric equalizer and leaves a message for the status line in notice.
bool RegisterAutoEqClass(HINSTANCE instance);
INT_PTR CALLBACK AutoEqProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam);
bool ChooseHeadphonePreset(HWND owner, MaximusParametricEq& eq, std::wstring& notice);

INT_PTR ShowSettings(HWND owner);
// Playback options chosen in the Settings dialog and stored in the per-user registry.
struct PlaybackPreferences {
    bool sidecarSubtitles = true;
    bool keylessSearch = true; // search through the service's website when no API key is stored
    DWORD conversionFormat = 0;
    bool operator==(const PlaybackPreferences&) const = default;
};
// The options before the user changes any. The search without an API key uses the endpoints of the sites themselves, which
// their terms do not allow (docs\Licenses-and-Third-Party-Services.md, § 2 bis): unavailable in the Store app.
PlaybackPreferences DefaultPlaybackPreferences(bool packaged);
LSTATUS ReadPlaybackPreferences(PlaybackPreferences& prefs);
// Main window opacity (HKCU\Software\MaximusAudio\Studio, value Opacity, 30 to 100%).
inline constexpr int kMinOpacity = 30;
int ReadOpacity();
LSTATUS WriteOpacity(int percent);
void ApplyOpacity(HWND window, int percent); // 100%: plain opaque window (no WS_EX_LAYERED)
// Chosen opacity, or 100% while a video (Media Engine, WebView2) is shown in the studio: readable image and the
// same rendering on any graphics card (DirectComposition surfaces under WS_EX_LAYERED).
void RefreshOpacity(HWND window);
void HoldOpaque(HWND page, bool hold);
// True once, the first time the studio goes to the tray (HKCU\Software\MaximusAudio\Studio, value TrayHint): the tray
// then explains that the application keeps running. False when it was already told or cannot be remembered.
bool TakeTrayHint();
// True while the tray window owns the studio: closing the studio then only hides it.
bool OwnedByTray(HWND studio);
}
