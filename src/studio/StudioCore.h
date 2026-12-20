#pragma once
// WinRT types stay private to the implementation files.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "EqualizerSettings.h"
#include "MaximusRoom.h"
#include "OutputOptionsSettings.h"
#include "ParametricEqSettings.h"

#include <array>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio {

inline constexpr wchar_t kWindowClass[] = L"MaximusAudio.Tray";
inline constexpr wchar_t kMutexName[] = L"Local\\MaximusAudio.Tray";
inline constexpr UINT WM_APP_TRAY = WM_APP + 1;
inline constexpr UINT WM_APP_REFRESH = WM_APP + 2;
inline constexpr UINT WM_APP_SPATIAL_DONE = WM_APP + 3;
// Studio -> tray (SendMessage, same thread): wParam = SelectionKind, lParam = const wchar_t* Windows subtype.
inline constexpr UINT WM_APP_SPATIAL_SELECT = WM_APP + 4;
// Second instance -> first: open the studio (launch from the Start menu or Explorer).
inline constexpr UINT WM_APP_SHOW_STUDIO = WM_APP + 5;
// The studio's close box, Alt+F4 and Esc only hide it while the tray owns it. Posted to the tray (wParam = 1 the first
// time ever: the balloon explains that the application keeps running) and sent to the Player page (an online video
// pauses, since it plays only while its picture is shown; audio goes on).
inline constexpr UINT WM_APP_STUDIO_HIDDEN = WM_APP + 6;
// Settings -> tray (posted, wParam = language choice) once OK saved a different language. A studio the tray owns never
// closes by itself, so the tray applies the language and reopens the studio on the same page, as its Language menu does.
inline constexpr UINT WM_APP_LANGUAGE = WM_APP + 7;

// Program and dialog (.rc) texts are English. Every other language is a gettext catalog, locales\<tag>.po, embedded in
// the executable (I18n.cpp). The choice is stored in HKCU\Software\MaximusAudio (value Language: "auto", "en" or a
// catalog tag); "auto" follows the user's preferred Windows UI languages.
inline constexpr DWORD kMaxLanguageChoices = 64;
DWORD LanguageChoiceCount();                         // 0 = Automatic, 1 = English, 2.. = one per catalog, sorted by tag
const wchar_t* LanguageLabel(DWORD choice);          // the catalog's own name ("Fran\u00e7ais"); Automatic is translated
std::wstring_view LanguageChoiceTag(DWORD choice);   // "" for Automatic, "en", then the catalog tag
DWORD CurrentLanguageChoice();
LSTATUS SetLanguageChoice(DWORD choice, bool applyNow = true);
void ReloadUiLanguage();
std::wstring_view CurrentUiLanguage();               // "en" or the active catalog's tag
void SetUiLanguage(std::wstring_view tag);           // applies without saving (tests); a tag without catalog selects English
std::wstring MatchUiLanguage(std::wstring_view tag); // catalog tag for a Windows tag ("fr-CA" -> "fr"); empty = none
std::wstring WindowsUiLanguage();                    // what Automatic selects: the first preferred language with a catalog, else "en"
wchar_t DecimalPoint();                              // decimal separator of the UI language
std::wstring UiLanguageCode();                       // primary subtag: "en", "fr"...
std::wstring UiLocaleName();                         // "en-US" for English, else the catalog tag
// English literal -> text in the current language (the English text when there is no translation).
const wchar_t* Tr(const wchar_t* english);
// Like Tr, then fills the template as swprintf does (%ls for texts, %d, %u, %.1f...).
std::wstring TrFormat(const wchar_t* english, ...);
// Marks the English text of a constant table; Tr translates it when it is displayed.
constexpr const wchar_t* TrNoop(const wchar_t* english) { return english; }
// Translates the caption and the texts of the direct child controls of a dialog created from the resources.
void TranslateDialog(HWND dialog);

struct CatalogEntry { std::wstring english, translated; };
struct Catalog {
    std::wstring tag;                  // header "Language"
    std::wstring name;                 // header "Language-Name": the language's own name
    std::vector<CatalogEntry> entries; // file order, duplicates included so that tests can report them
};
// Parses a gettext .po file (UTF-8): msgid/msgstr pairs, quoted continuation lines, # comments; the empty msgid is the
// header. Contexts and plural forms are not supported. On failure returns false and describes the problem in `error`.
bool ParseCatalog(std::string_view utf8, Catalog& catalog, std::wstring* error = nullptr);

std::wstring ToLower(std::wstring_view text);
bool ContainsNoCase(std::wstring_view text, std::wstring_view part);
// Lowercase "{guid}" from a GUID (with or without braces) or an MMDevice id; empty if invalid.
std::wstring NormalizeGuid(std::wstring_view text);
bool IsNullGuid(std::wstring_view text); // empty, invalid or null GUID
bool SameGuid(std::wstring_view a, std::wstring_view b);

enum class PackState { Unavailable, Unsupported, NotSelected, Selected };
struct PackInfo {
    PackState state = PackState::Unavailable;
    HRESULT error = E_PENDING;
};
PackInfo QueryEffectPack(const std::wstring& endpointId, bool capture);
std::wstring PackDescription(const PackInfo& pack);
struct Endpoint {
    std::wstring id;   // full MMDevice id: {0.0.0.00000000}.{guid}
    std::wstring guid; // lowercase {guid} (MMDevices\Audio\Render subkey)
    std::wstring name;
    std::wstring instanceId; // present PnP devnode, checked through Configuration Manager
    bool isDefault = false;
    bool maximusInstalled = false; // the effect is declared in FxProperties
    bool sysFxDisabled = false;    // "Audio enhancements" turned off: Windows loads no effect
    PackInfo pack;
    bool hasMaximusPath() const { return maximusInstalled || pack.state == PackState::Selected; }
};

// Active outputs; COM must be initialized on the calling thread.
std::vector<Endpoint> EnumerateEndpoints();
struct AudioResolution { DWORD hz{}; WORD bits{}, channels{}; bool floating{}; };
struct AudioQuality {
    AudioResolution shared, best;
    HRESULT probe = E_PENDING;
    bool higher() const { return best.hz > shared.hz || best.bits > shared.bits; }
};
AudioQuality RankFormats(AudioResolution shared, const std::function<HRESULT(DWORD, WORD, WORD)>& probe);
AudioQuality InspectQuality(const std::wstring& endpointId);
std::wstring QualityText(const AudioQuality& quality);
const Endpoint* FindDefaultEndpoint(const std::vector<Endpoint>& endpoints);
// Looks up an output by full id, GUID or part of the name (case-insensitive).
const Endpoint* FindEndpoint(const std::vector<Endpoint>& endpoints, std::wstring_view query);
// Default output for the console, multimedia and communications roles.
HRESULT SetDefaultOutput(const std::wstring& endpointId);
// Formats (lowercase "{guid}") of the "Spatial sound" list in Settings > Sound for this output;
// false when the Windows property is missing or has an unexpected format.
bool ReadOfferedSpatialFormats(const std::wstring& endpointId, std::vector<std::wstring>& formats);
// Posts `message` to `target` when an output appears, disappears or becomes the default output.
bool StartEndpointNotifications(HWND target, UINT message);
void StopEndpointNotifications();

struct Settings {
    DWORD outputMode = 0;
    DWORD profile = 1;
    std::vector<std::wstring> disabledEndpoints;   // lowercase GUIDs: Maximus effects off
    std::vector<std::wstring> spatialOffEndpoints; // lowercase GUIDs: effects on, Maximus spatial sound off
};

// ERROR_SUCCESS, ERROR_FILE_NOT_FOUND (missing key) or ERROR_ACCESS_DENIED; `settings` keeps its default values.
LSTATUS ReadSettings(Settings& settings);
LSTATUS WriteOutputMode(DWORD mode);
LSTATUS WriteProfile(DWORD profile);
LSTATUS SetEqualizerEnabled(bool enabled);
// Everything a personal profile stores: sound, effects, 3D scene and per-output activation.
struct Composition {
    DWORD mode = MAXIMUS_OUTPUT_BINAURAL;
    DWORD profile = MAXIMUS_PROFILE_IMMERSION;
    MaximusSoundSettings sound = maximus_eq::defaults;
    DWORD scene3d = 0;
    DWORD preamps = 0;
    // Per-output lists; endpointsKnown = false (profile from an older version, studio draft): left unchanged.
    bool endpointsKnown = false;
    std::vector<std::wstring> disabledEndpoints, spatialOffEndpoints;
    bool operator==(const Composition& other) const {
        return mode == other.mode && profile == other.profile &&
               maximus_eq::words(sound) == maximus_eq::words(other.sound) && scene3d == other.scene3d &&
               preamps == other.preamps && endpointsKnown == other.endpointsKnown &&
               disabledEndpoints == other.disabledEndpoints && spatialOffEndpoints == other.spatialOffEndpoints;
    }
};
LSTATUS ReadComposition(Composition& scene); // active settings, per-output lists included
// Publishes the settings (HKLM), then copies them into the default profile; `defaultSaved` receives the result of that
// copy (the publication's result if it failed), which never cancels applied settings.
LSTATUS ApplyComposition(const Composition& scene, LSTATUS* defaultSaved = nullptr);
LSTATUS ListCompositions(std::vector<std::wstring>& names);
// Without known lists, the profile stores the active lists of each output.
LSTATUS SaveComposition(const std::wstring& name, const Composition& scene);
LSTATUS LoadComposition(const std::wstring& name, Composition& scene);
// Deletes a personal profile (all versions); refuses the default one. ERROR_FILE_NOT_FOUND if it does not exist.
LSTATUS DeleteComposition(const std::wstring& name);
// Name under which the default personal profile (HKCU) is stored: a copy of the active settings that every settings
// write (studio, menu, command line) updates and that survives a reinstall. It is the French "Par defaut", kept
// byte for byte so that profiles saved by earlier versions stay readable; it is displayed through Tr(L"Default").
inline constexpr wchar_t kDefaultComposition[] = L"Par d\u00e9faut";
std::wstring CompositionDisplayName(std::wstring_view name);
std::wstring CompositionName(std::wstring_view displayed); // displayed or typed name -> stored name
LSTATUS SyncDefaultComposition();                          // active settings -> default profile
// Fills the machine sound settings from the default profile when they were never written (first install or
// reinstall). Independently, publishes the user's copy of the room when the machine copy is missing.
LSTATUS RestoreDefaultComposition();
// Room of the "My room" ambience: global, not part of a profile. The machine copy (the one the effect reads) wins over
// the user's copy; a stored room is sanitized, so `room` is always valid. ERROR_FILE_NOT_FOUND: nothing stored.
LSTATUS ReadRoom(MaximusRoom& room);
// Sanitizes the room, publishes it to the machine copy and saves the user's copy. ERROR_FILE_NOT_FOUND: the effect is
// not installed, only the user's copy was saved. Any other machine failure saves nothing.
LSTATUS WriteRoom(const MaximusRoom& room);
// Multichannel speaker positions, in channel-mask order. The layout is validated against the current room and shares
// the same machine/user persistence behavior as the room itself.
LSTATUS ReadRoomLayout(MaximusRoomLayout& layout);
LSTATUS WriteRoomLayout(const MaximusRoomLayout& layout);
// Auto EQ correction: global like the room (not part of a profile), same machine and user copies, same rules. A stored
// record is always valid; nothing stored gives `maximus_peq::off` and ERROR_FILE_NOT_FOUND.
LSTATUS ReadParametricEq(MaximusParametricEq& eq);
// Sanitizes the record, publishes it to the machine copy and saves the user's copy (ERROR_FILE_NOT_FOUND: the effect is
// not installed, only the user's copy was saved).
LSTATUS WriteParametricEq(const MaximusParametricEq& eq);
// Output options (balance, loudness, mono, swap, limiter ceiling): global like the Auto EQ, same machine and user copies
// and same rules. A stored record is always valid; nothing stored gives `maximus_output::defaults` and ERROR_FILE_NOT_FOUND.
LSTATUS ReadOutputOptions(MaximusOutputOptions& options);
LSTATUS WriteOutputOptions(const MaximusOutputOptions& options);
// Modal: returns when the studio is really closed. Owned by the tray window (class kWindowClass), the studio only hides
// when the user closes it; the owner ends it with EndDialog (tray menu Exit, language change).
INT_PTR RunStudio(HINSTANCE instance, HWND owner, HWND& active, UINT command = 0);
// Brings back a studio hidden in the tray or minimized, and activates it.
void RevealStudio(HWND studio);
// Every custom window class used by the dialog templates; each new class is registered here so that the studio and
// the layout test create the same pages.
bool RegisterStudioClasses(HINSTANCE instance);
inline constexpr wchar_t kRoomEditorClass[] = L"MaximusAudio.RoomEditor";
// WM_COMMAND notification (HIWORD) sent to the parent when the user moves the listener or a speaker.
inline constexpr WORD ROOMN_CHANGED = 0x0401;
inline constexpr UINT ROOMM_SETROOM = WM_USER + 10; // lParam = const MaximusRoom*
inline constexpr UINT ROOMM_GETROOM = WM_USER + 11; // lParam = MaximusRoom*: displayed room
inline constexpr UINT ROOMM_SETLAYOUT = WM_USER + 12; // lParam = const MaximusRoomLayout*
inline constexpr UINT ROOMM_GETLAYOUT = WM_USER + 13; // lParam = MaximusRoomLayout*: displayed layout
bool RegisterRoomEditor(HINSTANCE instance);
// Maximus effects (EQ, preamp, pitch, limiter) on an output; updates the default profile.
LSTATUS SetMaximusEnabled(const std::wstring& endpointGuid, bool enabled);
bool IsMaximusEnabled(const Settings& settings, const std::wstring& endpointGuid);
// Maximus 3D spatial sound on an output, independent of the effects; updates the default profile.
LSTATUS SetSpatialEnabled(const std::wstring& endpointGuid, bool enabled);
bool IsSpatialEnabled(const Settings& settings, const std::wstring& endpointGuid);
std::wstring SettingsErrorText(LSTATUS status);

inline constexpr wchar_t kEqualizerClass[] = L"MaximusAudio.Equalizer";
// WM_COMMAND notification (HIWORD) sent to the parent when the user moves a slider.
inline constexpr WORD EQN_CHANGED = 0x0400;
inline constexpr UINT EQM_SETCURVE = WM_USER + 1; // lParam = const MaximusEqualizer*
inline constexpr UINT EQM_GETCURVE = WM_USER + 2; // lParam = MaximusEqualizer*: displayed curve
bool RegisterEqualizerControl(HINSTANCE instance);
struct EqPreset { const wchar_t* name; MaximusEqualizer (*curve)(int bands); };
const std::vector<EqPreset>& EqualizerPresets();
// Hover preview of the tray icon, full screen on double-click; loopback capture of the default output.
// Values are persisted (HKCU\Software\MaximusAudio\Visualizer): append new styles at the end.
enum class VisualizerStyle {
    Spectrum, Disco, Oscilloscope, Mirror, Circle, Squares, EqLine, Waterfall, Waves,
    Bubbles, Laser, Lightning, Notes, Fountains, // animated scenes: particles and beams driven by the spectrum
    Diamond, DiscoBall, Kaleidoscope, Starfield, Fireworks, LavaLamp, // gem, mirror ball, mandala, warp flight, bursts, blobs
    PlasmaBall, Speaker, Tunnel, VuMeters, Vinyl, Aurora, // plasma globe, loudspeakers, tunnel flight, analog needles, record, northern lights
    Count
};
// Anchoring of bars and lines: they rise from the bottom, open around the center or hang from the top.
enum class VisualizerPlacement { Bottom, Center, Top, Count };
const wchar_t* VisualizerStyleLabel(VisualizerStyle style);
bool VisualizerStyleUsesPlacement(VisualizerStyle style); // false for Mirror, Circle and the animated scenes
const wchar_t* VisualizerStyleHint(VisualizerStyle style); // description shown on the Visualizer page
VisualizerStyle CurrentVisualizerStyle();
void SetVisualizerStyle(VisualizerStyle style);
const wchar_t* VisualizerPlacementLabel(VisualizerPlacement placement);
VisualizerPlacement CurrentVisualizerPlacement();
void SetVisualizerPlacement(VisualizerPlacement placement);
// Colors of a style, stored per style (binary value Palette<N>): a three-color gradient (low to high frequencies, or
// base to top depending on the style), an accent (peaks, reflections, beam cores) and a background. `animated` slowly
// rotates the hues of the gradient and the accent; the background stays fixed.
struct VisualizerPalette {
    enum Slot { Low, Middle, High, Accent, Background, SlotCount };
    std::array<COLORREF, SlotCount> colors{};
    bool animated = false;
    bool operator==(const VisualizerPalette&) const = default;
};
VisualizerPalette DefaultVisualizerPalette(VisualizerStyle style);
VisualizerPalette CurrentVisualizerPalette(VisualizerStyle style);
void SetVisualizerPalette(VisualizerStyle style, const VisualizerPalette& palette); // saves and redraws
void ResetVisualizerPalette(VisualizerStyle style);                                // the style's original colors
// Ready-made color sets for the palette of any style (page "Visualizer", combo "Color theme").
struct VisualizerTheme { const wchar_t* name; VisualizerPalette palette; };
const std::vector<VisualizerTheme>& VisualizerThemes();
// Index in VisualizerThemes() of the theme equal to `palette`, -1 for a palette of your own.
int MatchVisualizerTheme(const VisualizerPalette& palette);
// Live preview of the current style (studio Visualizer page): a child control that captures sound only while it is
// visible; double-click: full screen.
inline constexpr wchar_t kVisualizerPanelClass[] = L"MaximusAudio.VisualizerPanel";
bool RegisterVisualizerPanel(HINSTANCE instance);
// Style bit of a panel standing in for a video picture (media without picture): its window text is the caption drawn over
// the visualizer, double-click goes to the parent window.
inline constexpr DWORD kVisualizerCaption = 0x0001;
// Panel of the Karaoke page: while no lyrics are being followed, it shows sample lines in the chosen look.
void SetVisualizerLyricsPreview(HWND panel, bool enabled);
void ShowVisualizerPreview(HINSTANCE instance, const RECT& anchor, const std::wstring& caption);
void HideVisualizerPreview();
void ShowVisualizerFullScreen(HINSTANCE instance);
// Resizable floating view, always on top, position remembered; `notify` receives WM_APP_REFRESH on open and close
// (the studio and menu checkboxes must be updated).
bool ShowVisualizerOverlay(HINSTANCE instance, HWND notify);
void CloseVisualizerOverlay();
bool VisualizerOverlayVisible();
void CloseVisualizer(); // closes every view and releases Direct2D
// Spectrum of the played sound (default output, after Maximus) per equalizer band, for the equalizer view.
// Capture runs as long as a subscriber (AcquireSpectrum) or the visualizer uses it.
void AcquireSpectrum();
void ReleaseSpectrum();
// Optional continuous spectrum: `points` frequencies spread logarithmically from lowHz to highHz, smoothed to 1/6 octave.
struct SpectrumCurve {
    double lowHz = 20.0, highHz = 20000.0;
    int points = 0;
    float* levels = nullptr;
};
// levels[0..bands) and curve->levels: 0..1 for -60..0 dB full scale; false (levels at 0) without recent sound or
// without a subscription.
bool SpectrumBands(int bands, float* levels, const SpectrumCurve* curve = nullptr);

inline constexpr DWORD kOutputModeCount = MAXIMUS_OUTPUT_COUNT;
inline constexpr DWORD kAmbienceCount = MAXIMUS_AMBIENCE_COUNT;
inline constexpr DWORD kProfileCount = MAXIMUS_PROFILE_COUNT;
const wchar_t* OutputModeLabel(DWORD mode); // label in the UI language
const wchar_t* OutputModeKey(DWORD mode);   // short ASCII name (command line)
const wchar_t* OutputModeHint(DWORD mode);  // one-line description in the UI language
// Command-line name of a mode: its key, "headphones" (binaural) or its number.
bool ParseOutputMode(std::wstring_view text, DWORD& mode);
const wchar_t* AmbienceLabel(DWORD ambience);
const wchar_t* RoomPresetLabel(int preset);     // maximus_room::Preset(preset), in the UI language
const wchar_t* RoomMaterialLabel(int material); // maximus_room::Material, in the UI language
const wchar_t* ProfileLabel(DWORD profile);
const wchar_t* ProfileKey(DWORD profile);

inline constexpr wchar_t kSpatialOff[] = L"{00000000-0000-0000-0000-000000000000}";
inline constexpr int kSpatialCallFailed = -1;

struct SpatialFormat {
    const wchar_t* key;   // short ASCII name: "sonic", "atmos-headphones"...
    const wchar_t* label; // label in the UI language
    std::wstring subtype; // lowercase "{guid}"
};

struct SpatialInfo {
    bool available = false;             // configuration read
    bool supported = false;             // the output accepts spatial sound
    std::wstring defaultFormat;         // empty = off
    std::wstring activeFormat;          // empty = none
    std::vector<SpatialFormat> formats; // formats Windows offers for the output, plus the current one
};

const std::vector<SpatialFormat>& KnownSpatialFormats();
const SpatialFormat* FindKnownFormat(std::wstring_view keyOrSubtype);
std::wstring SpatialFormatLabel(std::wstring_view subtype);
SpatialInfo QuerySpatial(const std::wstring& endpointId);
// Asynchronous change; `done(status)` is called on any thread (0 = success).
bool BeginSetSpatialFormat(const std::wstring& endpointId, const std::wstring& subtype, std::function<void(int)> done);
// Blocking change for the command line (MTA thread).
int SetSpatialFormatBlocking(const std::wstring& endpointId, const std::wstring& subtype);
const wchar_t* SpatialStatusName(int status); // ASCII: Succeeded, AccessDenied...
const wchar_t* SpatialStatusText(int status); // text in the UI language
// Posts `message` to `target` when the spatial sound of the output changes (replaces the previous subscription).
void WatchSpatialConfiguration(const std::wstring& endpointId, HWND target, UINT message);
void StopSpatialWatch();
void ShutdownWinRt();
// Studio installed through an MSIX package (Microsoft Store).
bool RunningPackaged();
// MSIX package launched by the user; false for the startup task or outside a package.
bool LaunchedFromPackage();

// Spatial sound of an output: Maximus 3D, a Windows format (Sonic, Dolby, DTS) or none. Maximus effects are separate.
enum class SelectionKind { Maximus, WindowsFormat, Off };
enum class MaximusSpatialSetup { Ready, ChoosePack, EnableEnhancements, NoPath };
MaximusSpatialSetup SpatialSetupFor(const Endpoint& endpoint);
std::wstring SpatialSetupHint(const Endpoint& endpoint);
struct Selection {
    SelectionKind kind = SelectionKind::Off;
    std::wstring format; // subtype of the Windows format
};
Selection CurrentSelection(const Endpoint& endpoint, const Settings& settings, const SpatialInfo& spatial);
std::wstring SelectionLabel(const Selection& selection);

// Shows the tray icon in the Windows 11 taskbar on first run (TrayPromotion.cpp); not in the packaged app, which leaves the
// taskbar settings to the user.
bool PromoteNotifyIcon();
// Called by wWinMain (Main.cpp).
int RunCli(int argc, wchar_t** argv); // CommandLine.cpp
int RunTray(HINSTANCE instance);      // TrayIcon.cpp

} // namespace maximus_studio
