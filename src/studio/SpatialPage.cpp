// Spatial page of the studio: Maximus 3D output mode, scene direction (azimuth and elevation of the whole scene),
// ambience, and the My room editor (room size, materials, speaker layout and an interactive room view).
// All of it runs on the UI thread. The room and its speaker layout are edited in memory through the room editor
// control (ROOMM_* messages) and are only written to the registry by the composition autosave (SaveRoom), so the
// page keeps two pending flags instead of saving on every drag.
#include "StudioPages.h"
#include "RoomEditor.h"
#include "StudioLayout.h"
#include <shellapi.h>
#include <cmath>
#include <cstring>
#include <memory>

namespace maximus_studio::pages {
namespace {

namespace editor = room_editor;

// The sliders of the Space group (ambience level and stereo width, in percent) that are stored in the composition.
constexpr SoundSlider kSpaceSliders[] = {
    {IDC_ROOM_LEVEL, IDC_ROOM_LEVEL_VALUE, 0, 200, 10, &MaximusSoundSettings::ambience_percent, Unit::Percent},
    {IDC_WIDTH, IDC_WIDTH_VALUE, 0, 200, 10, &MaximusSoundSettings::width_percent, Unit::Percent},
};

// Slider indexes: azimuth 0..12 (-90..+90 degrees), elevation 0..8 (-60..+60), in 15-degree steps.
constexpr int kAzimuthCenter = 6, kElevationCenter = 4;

// Width, depth and height of the room in tenths of a metre; the material lists follow editor::Group.
constexpr int kSizeSliders[] = {IDC_ROOM_DIM_WIDTH, IDC_ROOM_DIM_DEPTH, IDC_ROOM_DIM_HEIGHT};
constexpr int kSizeValues[] = {IDC_ROOM_DIM_WIDTH_VALUE, IDC_ROOM_DIM_DEPTH_VALUE, IDC_ROOM_DIM_HEIGHT_VALUE};
constexpr int kMaterialLists[] = {IDC_ROOM_WALLS, IDC_ROOM_FLOOR, IDC_ROOM_CEILING};
static_assert(std::size(kMaterialLists) == editor::kGroupCount);

// Posted to the page when the room could not be saved during an autosave: the notice must come after the autosave's own.
constexpr UINT WM_ROOM_NOT_SAVED = WM_USER + 40;

// Per-page state, allocated in WM_INITDIALOG and freed in WM_DESTROY (reached through DWLP_USER).
struct SpatialView {
    bool roomPending = false; // the room was edited and is not saved yet
    bool layoutPending = false;
};

SpatialView* ViewOf(HWND page) { return reinterpret_cast<SpatialView*>(GetWindowLongPtrW(page, DWLP_USER)); }

// Position of a control id in a list of three (size sliders or material lists), or -1.
int IndexOf(const int (&ids)[3], int id) {
    const auto found = std::find(std::begin(ids), std::end(ids), id);
    return found == std::end(ids) ? -1 : static_cast<int>(found - std::begin(ids));
}

// Text for a slider angle; the sign means left or down when negative, right or up when positive.
std::wstring AngleText(int degrees, bool vertical) {
    const int angle = std::abs(degrees);
    if (!degrees) return Tr(L"Center");
    if (vertical) return degrees < 0 ? TrFormat(L"%d° down", angle) : TrFormat(L"%d° up", angle);
    return degrees < 0 ? TrFormat(L"%d° left", angle) : TrFormat(L"%d° right", angle);
}

void ShowOrientation(HWND page) {
    SetDlgItemTextW(page, IDC_AZIMUTH_VALUE, AngleText((SliderPos(page, IDC_AZIMUTH) - kAzimuthCenter) * 15, false).c_str());
    SetDlgItemTextW(page, IDC_ELEVATION_VALUE, AngleText((SliderPos(page, IDC_ELEVATION) - kElevationCenter) * 15, true).c_str());
}

// The scene sliders are only meaningful when the 3D scene option is checked.
void EnableOrientation(HWND page, bool on) {
    for (const int id : {IDC_AZIMUTH, IDC_AZIMUTH_VALUE, IDC_ELEVATION, IDC_ELEVATION_VALUE})
        EnableWindow(GetDlgItem(page, id), on);
}

// The room editor control owns the live room and layout; the page reads and writes them with its messages.
MaximusRoom EditorRoom(HWND page) {
    MaximusRoom room = maximus_room::Default();
    SendDlgItemMessageW(page, IDC_ROOM_EDITOR, ROOMM_GETROOM, 0, reinterpret_cast<LPARAM>(&room));
    return room;
}

void SetEditorRoom(HWND page, const MaximusRoom& room) {
    SendDlgItemMessageW(page, IDC_ROOM_EDITOR, ROOMM_SETROOM, 0, reinterpret_cast<LPARAM>(&room));
}

MaximusRoomLayout EditorLayout(HWND page) {
    MaximusRoom room = EditorRoom(page);
    MaximusRoomLayout layout = maximus_room_layout::Default(room);
    SendDlgItemMessageW(page, IDC_ROOM_EDITOR, ROOMM_GETLAYOUT, 0, reinterpret_cast<LPARAM>(&layout));
    return layout;
}

void SetEditorLayout(HWND page, const MaximusRoomLayout& layout) {
    SendDlgItemMessageW(page, IDC_ROOM_EDITOR, ROOMM_SETLAYOUT, 0, reinterpret_cast<LPARAM>(&layout));
}

// Lengths are shown in metres with one decimal, using the decimal separator of the user.
std::wstring Metres(float value) { return TrFormat(L"%ls m", editor::FormatNumber(value, 1, DecimalPoint()).c_str()); }

void ShowModeHint(HWND page) {
    const int mode = Selected(page, IDC_MODE);
    SetDlgItemTextW(page, IDC_SPATIAL_MODE_HINT, mode >= 0 ? OutputModeHint(static_cast<DWORD>(mode)) : L"");
}

// The size sliders count tenths of a metre, hence the factor 10.
void ShowRoomSizes(HWND page, const MaximusRoom& room) {
    for (int axis = 0; axis < 3; ++axis) {
        const float size = editor::Size(room, axis);
        SendDlgItemMessageW(page, kSizeSliders[axis], TBM_SETPOS, TRUE, std::lround(size * 10.0f));
        SetDlgItemTextW(page, kSizeValues[axis], Metres(size).c_str());
    }
}

// A list of `fixed` entries, plus a last one that only names a state that none of them describes ("Custom", "Mixed").
void ShowChoice(HWND page, int id, int fixed, int choice, const wchar_t* other) {
    HWND list = GetDlgItem(page, id);
    const int count = static_cast<int>(SendMessageW(list, CB_GETCOUNT, 0, 0));
    if (choice < 0 && count == fixed) SendMessageW(list, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(other));
    else if (choice >= 0 && count > fixed) SendMessageW(list, CB_DELETESTRING, fixed, 0);
    SendMessageW(list, CB_SETCURSEL, choice >= 0 ? choice : fixed, 0);
}

// Text summary under the editor: distance and direction of the two front speakers, their angular span and the
// reverberation time. The front pair of the current layout replaces the speakers of the room only for these
// calculations, so that they describe what is really placed (multichannel layouts use other labels and wording).
void ShowRoomReadout(HWND page, const MaximusRoom& room, const MaximusRoomLayout& layout) {
    MaximusRoom frontPair = room;
    std::memcpy(frontPair.speaker_m[0], layout.speaker_m[0], sizeof(frontPair.speaker_m[0]));
    std::memcpy(frontPair.speaker_m[1], layout.speaker_m[1], sizeof(frontPair.speaker_m[1]));
    const auto direction = [&](int speaker) {
        return AngleText(static_cast<int>(std::lround(maximus_room::SpeakerAzimuthDeg(frontPair, speaker))), false);
    };
    const std::wstring span = layout.layout == MAXIMUS_ROOM_LAYOUT_2_0
        ? TrFormat(L"Stereo angle: %d°", static_cast<int>(std::lround(maximus_room::SpeakerSpanDeg(frontPair))))
        : TrFormat(L"Front span: %d°", static_cast<int>(std::lround(maximus_room::SpeakerSpanDeg(frontPair))));
    const std::wstring rt60 = layout.layout == MAXIMUS_ROOM_LAYOUT_2_0
        ? TrFormat(L"Reverberation (RT60): %ls s", editor::FormatNumber(maximus_room::Rt60(room), 2, DecimalPoint()).c_str())
        : TrFormat(L"%ls - RT60: %ls s", maximus_room_layout::Name(layout.layout),
                   editor::FormatNumber(maximus_room::Rt60(room), 2, DecimalPoint()).c_str());
    const std::wstring text =
        TrFormat(L"Left speaker: %ls, %ls", Metres(maximus_room::SpeakerDistance(frontPair, 0)).c_str(), direction(0).c_str()) +
        L"\r\n" +
        TrFormat(L"Right speaker: %ls, %ls", Metres(maximus_room::SpeakerDistance(frontPair, 1)).c_str(), direction(1).c_str()) +
        L"\r\n" + span + L"\r\n" + rt60;
    SetDlgItemTextW(page, IDC_ROOM_READOUT, text.c_str());
}

// Everything on the page that describes the room, from the room itself; sends no notification.
void ShowRoom(HWND page, const MaximusRoom& room) {
    ShowRoomSizes(page, room);
    ShowChoice(page, IDC_ROOM_PRESET, maximus_room::kPresetCount, editor::MatchingPreset(room), Tr(L"Custom"));
    const MaximusRoomLayout layout = EditorLayout(page);
    ShowChoice(page, IDC_ROOM_LAYOUT, MAXIMUS_ROOM_LAYOUT_COUNT, static_cast<int>(layout.layout), Tr(L"Custom"));
    for (int group = 0; group < editor::kGroupCount; ++group)
        ShowChoice(page, kMaterialLists[group], maximus_room::kMaterialCount, editor::MaterialOf(room, group), Tr(L"Mixed"));
    ShowRoomReadout(page, room, layout);
}

// The room changed: the controls follow, the "My room" ambience applies it, and the next autosave stores it.
void RoomEdited(HWND page, const MaximusRoom& room) {
    ShowRoom(page, room);
    auto* view = ViewOf(page);
    if (!view) return;
    view->roomPending = true;
    view->layoutPending = true;
    if (Selected(page, IDC_AMBIENCE) != MAXIMUS_AMBIENCE_MY_ROOM) {
        SendDlgItemMessageW(page, IDC_AMBIENCE, CB_SETCURSEL, MAXIMUS_AMBIENCE_MY_ROOM, 0);
        Notice(page, Tr(L"My room ambience selected: it applies the room you edit."));
    }
    Changed(page);
}

// Applies `change` to the room of the editor; a change that leaves the room as it was only refreshes the controls.
template <typename Change>
void EditRoom(HWND page, Change change) {
    const MaximusRoom before = EditorRoom(page);
    MaximusRoom room = before;
    change(room);
    maximus_room::Sanitize(room);
    if (editor::SameRoom(before, room, 0.0f)) {
        ShowRoom(page, before);
        return;
    }
    SetEditorRoom(page, room);
    RoomEdited(page, room);
}

// Same idea as EditRoom for the speaker layout; the room is passed to the change because positions depend on its size.
template <typename Change>
void EditLayout(HWND page, Change change) {
    const MaximusRoom room = EditorRoom(page);
    const MaximusRoomLayout before = EditorLayout(page);
    MaximusRoomLayout layout = before;
    change(layout, room);
    maximus_room_layout::Sanitize(layout, room);
    if (std::memcmp(&before, &layout, sizeof(layout)) == 0) {
        ShowRoom(page, room);
        return;
    }
    SetEditorLayout(page, layout);
    if (auto* view = ViewOf(page)) view->layoutPending = true;
    ShowRoom(page, room);
    Changed(page);
}

// Reads the stored room back unless an edit is waiting to be saved: another studio or a registry edit may have changed it.
void SyncRoom(HWND page) {
    const auto* view = ViewOf(page);
    if (!view || view->roomPending || view->layoutPending) return;
    MaximusRoom stored{};
    ReadRoom(stored);
    MaximusRoomLayout layout{};
    ReadRoomLayout(layout);
    const bool roomSame = editor::SameRoom(EditorRoom(page), stored, 0.0f);
    const MaximusRoomLayout currentLayout = EditorLayout(page);
    const bool layoutSame = std::memcmp(&currentLayout, &layout, sizeof(layout)) == 0;
    if (roomSame && layoutSame) return;
    SetEditorRoom(page, stored);
    SetEditorLayout(page, layout);
    ShowRoom(page, stored);
}

// Saved with the autosave of the composition, before the composition itself, so that the engine finds the room already
// stored when "My room" gets selected. A failure never blocks the composition: the edit stays pending.
void SaveRoom(HWND page) {
    auto* view = ViewOf(page);
    if (!view || (!view->roomPending && !view->layoutPending)) return;
    if (view->roomPending) {
        const LSTATUS status = WriteRoom(EditorRoom(page));
        if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) {
            PostMessageW(page, WM_ROOM_NOT_SAVED, static_cast<WPARAM>(status), 0);
            return;
        }
        view->roomPending = false;
    }
    if (view->layoutPending) {
        const LSTATUS status = WriteRoomLayout(EditorLayout(page));
        if (status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND) {
            view->layoutPending = false;
            return;
        }
        PostMessageW(page, WM_ROOM_NOT_SAVED, static_cast<WPARAM>(status), 0);
    }
}

// One-line status of the default output: the setup hint, or the active spatial format and whether the Maximus
// effects are enabled on it. The device name is shortened to 40 characters.
std::wstring SpatialStatus() {
    const auto endpoints = EnumerateEndpoints();
    const Endpoint* device = FindDefaultEndpoint(endpoints);
    if (!device) return Tr(L"No active audio output.");
    Settings settings;
    ReadSettings(settings);
    const SpatialInfo spatial = QuerySpatial(device->id);
    std::wstring state = SpatialSetupHint(*device);
    if (state.empty() && !spatial.available) state = Tr(L"Windows spatial sound status is unavailable for this output.");
    if (state.empty()) {
        const Selection current = CurrentSelection(*device, settings, spatial);
        state = TrFormat(L"Active: %ls.", SelectionLabel(current).c_str()) + L" " +
                (IsMaximusEnabled(settings, device->guid) ? Tr(L"Maximus equalizer and effects on for this output.")
                                                           : Tr(L"Maximus effects off for this output (Outputs section)."));
    }
    std::wstring name = device->name;
    if (name.size() > 40) name = name.substr(0, 39) + L"\u2026";
    return TrFormat(L"Output: %ls", name.c_str()) + L". " + state;
}
}

// Fills the controls from a composition; Quiet suppresses the change notifications this would otherwise trigger.
void ShowSpatial(HWND page, const Composition& scene) {
    const Quiet quiet(page);
    SendDlgItemMessageW(page, IDC_MODE, CB_SETCURSEL, scene.mode, 0);
    ShowModeHint(page);
    CheckDlgButton(page, IDC_SCENE3D, scene.scene3d ? BST_CHECKED : BST_UNCHECKED);
    SendDlgItemMessageW(page, IDC_AZIMUTH, TBM_SETPOS, TRUE, maximus_settings::AzimuthIndex(scene.scene3d));
    SendDlgItemMessageW(page, IDC_ELEVATION, TBM_SETPOS, TRUE, maximus_settings::ElevationIndex(scene.scene3d));
    ShowOrientation(page);
    EnableOrientation(page, scene.scene3d != 0);
    SendDlgItemMessageW(page, IDC_AMBIENCE, CB_SETCURSEL, scene.sound.ambience, 0);
    ShowSliders(page, kSpaceSliders, scene.sound);
}

// Copies the controls into a composition, saving a pending room first. Returns false, after a notice, when the mode
// or the ambience has no selection; the scene code is 0 when the 3D scene option is off.
bool CollectSpatial(HWND page, Composition& scene) {
    SaveRoom(page);
    const int mode = Selected(page, IDC_MODE);
    if (mode < 0) { Notice(page, Tr(L"Select a Maximus 3D output mode.")); return false; }
    scene.mode = static_cast<DWORD>(mode);
    scene.scene3d = IsDlgButtonChecked(page, IDC_SCENE3D) == BST_CHECKED
                        ? maximus_settings::SceneCode(SliderPos(page, IDC_AZIMUTH), SliderPos(page, IDC_ELEVATION)) : 0;
    const int ambience = Selected(page, IDC_AMBIENCE);
    if (ambience < 0) { Notice(page, Tr(L"Select an ambience.")); return false; }
    scene.sound.ambience = ambience;
    for (const auto& slider : kSpaceSliders) scene.sound.*slider.field = SliderPos(page, slider.id);
    return true;
}

// Called when the page becomes current or the system changed: hint, room from the registry, and output status.
void RefreshSpatial(HWND page) {
    if (!page || !StateOf(page)) return;
    const Quiet quiet(page);
    ShowModeHint(page);
    SyncRoom(page);
    SetDlgItemTextW(page, IDC_SPATIAL_STATUS, SpatialStatus().c_str());
}

// Dialog procedure of the page. The first switch handles the dialog and slider messages; WM_COMMAND falls through to
// the second part, which dispatches on the control id and notification code.
INT_PTR CALLBACK SpatialProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_INITDIALOG: {
        for (DWORD i = 0; i < kOutputModeCount; ++i) AddItem(dlg, IDC_MODE, OutputModeLabel(i));
        for (DWORD i = 0; i < kAmbienceCount; ++i) AddItem(dlg, IDC_AMBIENCE, AmbienceLabel(i));
        for (int i = 0; i < maximus_room::kPresetCount; ++i) AddItem(dlg, IDC_ROOM_PRESET, RoomPresetLabel(i));
        for (uint32_t i = 0; i < MAXIMUS_ROOM_LAYOUT_COUNT; ++i)
            AddItem(dlg, IDC_ROOM_LAYOUT, TrNoop(maximus_room_layout::Name(i)));
        for (const int list : kMaterialLists)
            for (int i = 0; i < maximus_room::kMaterialCount; ++i) AddItem(dlg, list, RoomMaterialLabel(i));
        // Slider ranges: scene angles in 15-degree steps around the centre index; room sizes in tenths of a metre,
        // bounded by the minimum and maximum size of each axis.
        SetupSlider(dlg, IDC_AZIMUTH, 0, 2 * kAzimuthCenter, 3);
        SetupSlider(dlg, IDC_ELEVATION, 0, 2 * kElevationCenter, 2);
        for (const auto& slider : kSpaceSliders) SetupSlider(dlg, slider.id, slider.min, slider.max, slider.step);
        for (int axis = 0; axis < 3; ++axis)
            SetupSlider(dlg, kSizeSliders[axis], std::lround(maximus_room::kMinSize[axis] * 10.0f),
                        std::lround(maximus_room::kMaxSize[axis] * 10.0f), 5);
        SetDlgItemTextW(dlg, IDC_GLYPH + 2, L"\uE80F"); // the glyph of the "My room" group
        // The editor control starts from the stored room and layout; the readout is shown from it.
        SetWindowLongPtrW(dlg, DWLP_USER, reinterpret_cast<LONG_PTR>(new SpatialView));
        MaximusRoom room{};
        ReadRoom(room);
        MaximusRoomLayout roomLayout{};
        ReadRoomLayout(roomLayout);
        SetEditorRoom(dlg, room);
        SetEditorLayout(dlg, roomLayout);
        ShowRoom(dlg, room);
        layout::Install(dlg, IDD_SPATIAL);
        return TRUE;
    }
    case WM_DESTROY:
        delete ViewOf(dlg);
        SetWindowLongPtrW(dlg, DWLP_USER, 0);
        return FALSE;
    case WM_APP_REFRESH:
        RefreshSpatial(dlg);
        return TRUE;
    // Posted by SaveRoom: the registry write failed, so tell the user (the edit stays pending and is retried).
    case WM_ROOM_NOT_SAVED:
        Notice(dlg, wParam == ERROR_ACCESS_DENIED ? std::wstring(Tr(L"Room not saved: access denied."))
                                                  : TrFormat(L"Room not saved: Windows error %ld.", static_cast<long>(wParam)));
        return TRUE;
    // Sliders: the Space sliders and scene angles only update their value text; a room size slider edits the room.
    case WM_HSCROLL: {
        const int id = SliderOf(lParam);
        if (const auto* slider = FindSlider(kSpaceSliders, id)) ShowSliderValue(dlg, *slider, SliderPos(dlg, id));
        else if (id == IDC_AZIMUTH || id == IDC_ELEVATION) ShowOrientation(dlg);
        else if (const int axis = IndexOf(kSizeSliders, id); axis >= 0) {
            // The slider counts tenths of a metre: a stray click on the thumb must not round a room set by hand.
            const float size = static_cast<float>(SliderPos(dlg, id)) / 10.0f;
            EditRoom(dlg, [&](MaximusRoom& room) {
                if (std::fabs(size - editor::Size(room, axis)) >= 0.05f) editor::Resize(room, axis, size);
            });
            return TRUE;
        } else return FALSE;
        Changed(dlg);
        return TRUE;
    }
    case WM_COMMAND:
        break;
    default:
        return FALSE;
    }
    const int id = LOWORD(wParam);
    const int code = HIWORD(wParam);
    // Enter inside the page is forwarded to the studio dialog that hosts it.
    if (id == IDOK) {
        SendMessageW(GetParent(dlg), WM_COMMAND, IDOK, 0);
        return TRUE;
    }
    // The editor control reports every change made with the mouse; the page refreshes its readout and autosaves.
    if (id == IDC_ROOM_EDITOR) {
        if (code != ROOMN_CHANGED) return FALSE;
        RoomEdited(dlg, EditorRoom(dlg));
        return TRUE;
    }
    // Combo boxes: mode and ambience go to the autosave; preset, layout and materials edit the room or its layout.
    if (code == CBN_SELCHANGE) {
        if (id == IDC_MODE) {
            ShowModeHint(dlg);
            Changed(dlg);
        } else if (id == IDC_AMBIENCE) Changed(dlg);
        else if (id == IDC_ROOM_PRESET) {
            const int preset = Selected(dlg, id); // the "Custom" entry only describes the room
            EditRoom(dlg, [&](MaximusRoom& room) {
                if (preset >= 0 && preset < maximus_room::kPresetCount) room = maximus_room::Preset(preset);
            });
        } else if (id == IDC_ROOM_LAYOUT) {
            const int layout = Selected(dlg, id);
            if (layout >= 0 && layout < MAXIMUS_ROOM_LAYOUT_COUNT)
                EditLayout(dlg, [layout](MaximusRoomLayout& value, const MaximusRoom& room) {
                    maximus_room_layout::AutoPlace(value, room, static_cast<uint32_t>(layout));
                });
        } else if (const int group = IndexOf(kMaterialLists, id); group >= 0) {
            const int material = Selected(dlg, id); // SetMaterial ignores the "Mixed" entry
            EditRoom(dlg, [&](MaximusRoom& room) { editor::SetMaterial(room, group, material); });
        } else return FALSE;
        return TRUE;
    }
    // Buttons: the scene option, the layout reset, and the link to the Windows sound settings of the default output.
    if (code != BN_CLICKED) return FALSE;
    switch (id) {
    case IDC_SCENE3D: {
        const bool on = IsDlgButtonChecked(dlg, IDC_SCENE3D) == BST_CHECKED;
        EnableOrientation(dlg, on);
        if (on) {
            SendDlgItemMessageW(dlg, IDC_MODE, CB_SETCURSEL, MAXIMUS_OUTPUT_BINAURAL, 0);
            ShowModeHint(dlg);
            Notice(dlg, Tr(L"Headphone mode selected. Set the scene direction."));
        }
        Changed(dlg);
        return TRUE;
    }
    case IDC_ROOM_RESET: {
        const int selected = Selected(dlg, IDC_ROOM_LAYOUT);
        if (selected >= 0 && selected < MAXIMUS_ROOM_LAYOUT_COUNT)
            EditLayout(dlg, [selected](MaximusRoomLayout& layout, const MaximusRoom& room) {
                maximus_room_layout::AutoPlace(layout, room, static_cast<uint32_t>(selected));
            });
        return TRUE;
    }
    case IDC_SPATIAL_SETTINGS: {
        const auto endpoints = EnumerateEndpoints();
        const Endpoint* device = FindDefaultEndpoint(endpoints);
        const std::wstring uri = device ? L"ms-settings:sound-properties?endpointId=" + device->id : L"ms-settings:sound";
        const auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(GetAncestor(dlg, GA_ROOT), L"open", uri.c_str(),
                                                                    nullptr, nullptr, SW_SHOWNORMAL));
        if (result <= 32) Notice(dlg, Tr(L"Windows Settings unavailable."));
        return TRUE;
    }
    default:
        return FALSE;
    }
}
}
