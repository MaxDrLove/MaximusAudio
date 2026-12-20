// Sound page of the studio (SoundProc): the profile selector, the equalizer (band count, presets, the interactive
// graph of EqualizerControl.cpp) and the bar of saved custom profiles. It also hosts the Auto EQ pane (AutoEqPage.cpp)
// as a child dialog that replaces the manual controls when the Auto EQ view is chosen. UI thread only; edits are
// autosaved through Changed, whole-profile operations go through Display, CollectAll and Activate of the main window.
#include "StudioPages.h"
#include "StudioLayout.h"
#include <array>

namespace maximus_studio::pages {
namespace {

// Switches between the manual view and the Auto EQ view. The Auto EQ pane is a child whose control id is IDD_AUTOEQ:
// it is shown only in the automatic view and every other control only in the manual one. The two radio buttons that
// choose the view stay visible in both.
void SelectEqView(HWND page, bool automatic) {
    for (HWND child = GetWindow(page, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        const int id = GetDlgCtrlID(child);
        if (id != IDC_EQ_MANUAL_VIEW && id != IDC_EQ_AUTO_VIEW)
            ShowWindow(child, (id == IDD_AUTOEQ) == automatic ? SW_SHOWNA : SW_HIDE);
    }
    Notice(page, EqViewHint(page));
}

// The graph control owns the curve while the user drags it, so it is read from there instead of from a copy.
MaximusEqualizer CurrentEq(HWND page) {
    MaximusEqualizer eq = maximus_eq::flat;
    SendDlgItemMessageW(page, IDC_EQ_GRAPH, EQM_GETCURVE, 0, reinterpret_cast<LPARAM>(&eq));
    return eq;
}

// Position of a band count in the list of allowed counts (8, 16, 24, 32), which is also the order of the combo box.
size_t BandIndex(int bands) {
    const auto& counts = maximus_eq::kBandCounts;
    return std::find(counts.begin(), counts.end(), bands) - counts.begin();
}

// Preset curves, computed once per band count.
const std::vector<MaximusEqualizer>& PresetCurves(int bands) {
    static std::array<std::vector<MaximusEqualizer>, maximus_eq::kBandCounts.size()> cache;
    auto& curves = cache.at(BandIndex(bands));
    if (curves.empty())
        for (const auto& preset : EqualizerPresets()) curves.push_back(preset.curve(bands));
    return curves;
}

// Selects the preset whose gains equal the current curve exactly, or none (the combo then shows its cue text for a
// custom curve). Called after every edit so that the combo never names a preset that was modified.
void SyncPreset(HWND page, const MaximusEqualizer& eq) {
    const auto& curves = PresetCurves(eq.bands);
    int match = -1;
    for (size_t i = 0; i < curves.size() && match < 0; ++i)
        if (std::equal(eq.gain_tenths, eq.gain_tenths + eq.bands, curves[i].gain_tenths)) match = static_cast<int>(i);
    SendDlgItemMessageW(page, IDC_EQ_PRESET, CB_SETCURSEL, match, 0);
}

// Shows an equalizer in all its controls. Quiet stops the programmatic updates from counting as user changes.
void DisplayEq(HWND page, const MaximusEqualizer& eq) {
    const Quiet quiet(page);
    CheckDlgButton(page, IDC_EQ_ENABLED, eq.enabled ? BST_CHECKED : BST_UNCHECKED);
    SendDlgItemMessageW(page, IDC_EQ_BANDS, CB_SETCURSEL, BandIndex(eq.bands), 0);
    SendDlgItemMessageW(page, IDC_EQ_GRAPH, EQM_SETCURVE, 0, reinterpret_cast<LPARAM>(&eq));
    SyncPreset(page, eq);
}

bool CollectEq(HWND page, MaximusEqualizer& eq) {
    eq = CurrentEq(page);
    eq.enabled = IsDlgButtonChecked(page, IDC_EQ_ENABLED) == BST_CHECKED;
    return maximus_eq::valid(eq);
}

// Choosing a preset replaces the curve (at the current band count) and turns the equalizer on.
void ApplyPreset(HWND dlg) {
    const int index = Selected(dlg, IDC_EQ_PRESET);
    const auto& presets = EqualizerPresets();
    if (index < 0 || index >= static_cast<int>(presets.size())) return;
    auto eq = PresetCurves(CurrentEq(dlg).bands)[index];
    eq.enabled = 1;
    DisplayEq(dlg, eq);
    Notice(dlg, TrFormat(L"Preset “%ls” applied; equalizer turned on.", Tr(presets[index].name)));
    Changed(dlg);
}

// Buttons of the custom profile bar: edit, load (recall), delete, and save (any other id). A profile is the whole
// studio state (a Composition) stored per Windows account. The combo lists display names while storage uses the stored
// name; the Default profile is special: it always follows the active settings, so it is never loaded from disk here,
// cannot be deleted, and saving it just commits the current state.
INT_PTR ProfileCommand(HWND dlg, int id) {
    auto* state = StateOf(dlg);
    if (!state) return TRUE;
    HWND root = GetParent(dlg);
    wchar_t typed[65]{};
    GetDlgItemTextW(dlg, IDC_NAME, typed, ARRAYSIZE(typed));
    // The list shows display names; the registry keeps the stored names (the Default profile has one fixed stored name).
    const std::wstring name = CompositionName(typed);
    const std::wstring shown = CompositionDisplayName(name);
    if (id == IDC_EDIT_PROFILE) {
        // Edit: open the named profile, or start a draft from the current profile and mode when no name was typed,
        // and make it the active sound at once so that the user hears the changes while adjusting.
        Composition draft;
        if (!name.empty()) {
            const auto status = LoadComposition(name, draft);
            if (status) { Report(dlg, Tr(L"Opening custom profile"), status); return TRUE; }
        } else {
            draft.profile = static_cast<DWORD>(Selected(dlg, IDC_PROFILE));
            draft.mode = static_cast<DWORD>(Selected(GetDlgItem(root, IDD_SPATIAL), IDC_MODE));
            SetDlgItemTextW(dlg, IDC_NAME, TrFormat(L"%ls - custom", ProfileLabel(draft.profile)).c_str());
        }
        Display(dlg, draft);
        const auto active = Activate(root, *state, draft,
                                     Tr(L"Profile opened and active. Adjust it, then save it under the same name or a new one."));
        if (active) Report(dlg, Tr(L"Activating profile"), active);
        return TRUE;
    }
    if (name.empty()) {
        Notice(dlg, Tr(L"Choose or type a custom profile name."));
        SetFocus(GetDlgItem(dlg, IDC_NAME));
        return TRUE;
    }
    if (id == IDC_RECALL) {
        Composition scene;
        const auto st = LoadComposition(name, scene);
        if (st) { Report(dlg, Tr(L"Reading custom profile"), st); return TRUE; }
        Display(dlg, scene);
        const auto active = Activate(root, *state, scene, Tr(L"Custom profile loaded and active."));
        if (active) Report(dlg, Tr(L"Applying custom profile"), active);
        return TRUE;
    }
    const bool isDefault = CompareStringOrdinal(name.c_str(), -1, kDefaultComposition, -1, TRUE) == CSTR_EQUAL;
    const auto entry = SendDlgItemMessageW(dlg, IDC_NAME, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
                                           reinterpret_cast<LPARAM>(shown.c_str()));
    if (id == IDC_DELETE) {
        if (isDefault) {
            Notice(dlg, Tr(L"The Default profile follows the active settings and can’t be deleted."));
            return TRUE;
        }
        if (entry == CB_ERR) { Notice(dlg, Tr(L"No custom profile has this name.")); return TRUE; }
        const std::wstring question =
            TrFormat(L"Delete the custom profile “%ls”?\n\nThe active settings won’t change.", shown.c_str());
        if (ShowBox(root, question, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return TRUE;
        const auto st = DeleteComposition(name);
        if (st && st != ERROR_FILE_NOT_FOUND) { Report(dlg, Tr(L"Deleting custom profile"), st); return TRUE; }
        SendDlgItemMessageW(dlg, IDC_NAME, CB_DELETESTRING, entry, 0);
        SetDlgItemTextW(dlg, IDC_NAME, L"");
        Notice(dlg, Tr(L"Custom profile deleted. The active settings are unchanged."));
        return TRUE;
    }
    if (isDefault) { // the Default profile always follows the active settings
        Commit(root, *state, true);
        return TRUE;
    }
    Composition scene;
    if (!CollectAll(root, scene)) return TRUE;
    if (entry != CB_ERR && ShowBox(root, Tr(L"Replace this custom profile?"), MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
        return TRUE;
    const auto st = SaveComposition(name, scene);
    if (st) Report(dlg, Tr(L"Saving"), st);
    else {
        if (entry == CB_ERR) AddItem(dlg, IDC_NAME, shown.c_str());
        Notice(dlg, Tr(L"Custom profile saved for your Windows account."));
    }
    return TRUE;
}

// Picking an entry of the name combo loads that profile at once. Names that do not fit the 64 character limit of the
// edit box are ignored.
void RecallSelected(HWND dlg) {
    const int index = Selected(dlg, IDC_NAME);
    wchar_t name[65]{};
    if (index < 0 || SendDlgItemMessageW(dlg, IDC_NAME, CB_GETLBTEXTLEN, index, 0) >= ARRAYSIZE(name)) return;
    SendDlgItemMessageW(dlg, IDC_NAME, CB_GETLBTEXT, index, reinterpret_cast<LPARAM>(name));
    SetDlgItemTextW(dlg, IDC_NAME, name);
    ProfileCommand(dlg, IDC_RECALL);
}
} // namespace

// The hint under the page: it depends on which of the two views is shown.
const wchar_t* EqViewHint(HWND page) {
    return IsDlgButtonChecked(page, IDC_EQ_AUTO_VIEW) == BST_CHECKED ?
        Tr(L"Test the output and microphone, measure the response, then optimize and review before applying.") :
        Tr(L"Changes are saved automatically to the Default profile.");
}

// Page to composition and back: ShowSound fills the controls without triggering an autosave, CollectSound reads the
// profile and the equalizer into the composition and refuses a curve that is not valid.
void ShowSound(HWND page, const Composition& scene) {
    const Quiet quiet(page);
    SendDlgItemMessageW(page, IDC_PROFILE, CB_SETCURSEL, scene.profile, 0);
    DisplayEq(page, scene.sound.eq);
}

bool CollectSound(HWND dlg, Composition& scene) {
    scene.profile = static_cast<DWORD>(Selected(dlg, IDC_PROFILE));
    if (!CollectEq(dlg, scene.sound.eq)) { Notice(dlg, Tr(L"Invalid equalizer curve.")); return false; }
    return true;
}

// Fills the combo boxes (profiles, band counts such as 8 (0-7), presets, saved custom profiles) and shows the settings
// at start. When the machine-wide settings cannot be read because the effect is not installed, the user's own Default
// profile is shown, so that a profile can still be prepared.
void InitializeSound(HWND dlg) {
    for (DWORD i = 0; i < kProfileCount; ++i) AddItem(dlg, IDC_PROFILE, ProfileLabel(i));
    for (int bands : maximus_eq::kBandCounts) {
        wchar_t label[24];
        swprintf_s(label, L"%d (0\u2013%d)", bands, bands - 1);
        AddItem(dlg, IDC_EQ_BANDS, label);
    }
    for (const auto& preset : EqualizerPresets()) AddItem(dlg, IDC_EQ_PRESET, Tr(preset.name));
    SendDlgItemMessageW(dlg, IDC_EQ_PRESET, CB_SETCUEBANNER, 0, reinterpret_cast<LPARAM>(Tr(L"Custom curve")));
    SendDlgItemMessageW(dlg, IDC_NAME, CB_LIMITTEXT, 64, 0);
    SendDlgItemMessageW(dlg, IDC_NAME, CB_SETCUEBANNER, 0, reinterpret_cast<LPARAM>(Tr(L"Custom profile name")));
    Composition scene;
    RestoreDefaultComposition(); // reinstall: HKLM settings are blank, the user's Default profile stays intact
    auto status = ReadComposition(scene);
    if (status == ERROR_SUCCESS) SyncDefaultComposition();
    else if (status == ERROR_FILE_NOT_FOUND) {
        Composition saved;
        if (LoadComposition(kDefaultComposition, saved) == ERROR_SUCCESS) scene = saved;
    }
    Display(dlg, scene);
    Notice(dlg, status == ERROR_SUCCESS ? std::wstring(Tr(L"Changes are saved automatically to the Default profile.")) :
                status == ERROR_FILE_NOT_FOUND ? std::wstring(Tr(L"Effect not installed. You can still prepare a profile.")) :
                TrFormat(L"Cannot read settings (error %ld).", status));
    std::vector<std::wstring> names;
    const auto listed = ListCompositions(names);
    if (listed != ERROR_SUCCESS) Report(dlg, Tr(L"Reading saved profiles"), listed);
    else for (const auto& name : names) AddItem(dlg, IDC_NAME, CompositionDisplayName(name).c_str());
}

// The Auto EQ pane is created once as a child dialog sharing the page area. Its control id is changed to IDD_AUTOEQ
// so that SelectEqView can tell it from the other children, and it is put at the bottom of the z-order, aligned
// to the bottom edge of the page. If it cannot be created, the Auto EQ view is disabled.
INT_PTR CALLBACK SoundProc(HWND dlg, UINT message, WPARAM wParam, LPARAM) {
    if (message == WM_INITDIALOG) {
        CheckRadioButton(dlg, IDC_EQ_MANUAL_VIEW, IDC_EQ_AUTO_VIEW, IDC_EQ_MANUAL_VIEW);
        if (HWND pane = CreateDialogW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_AUTOEQ), dlg, AutoEqProc)) {
            SetWindowLongPtrW(pane, GWLP_ID, IDD_AUTOEQ);
            TranslateDialog(pane);
            RECT area{}, paneArea{};
            GetClientRect(dlg, &area);
            GetClientRect(pane, &paneArea);
            SetWindowPos(pane, HWND_BOTTOM, 0, area.bottom - paneArea.bottom, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        } else {
            const DWORD error = GetLastError();
            EnableWindow(GetDlgItem(dlg, IDC_EQ_AUTO_VIEW), FALSE);
            Report(dlg, Tr(L"Opening section"), error);
        }
        layout::Install(dlg, IDD_SOUND);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    const int id = LOWORD(wParam);
    const int code = HIWORD(wParam);
    if (id == IDOK) {
        SendMessageW(GetParent(dlg), WM_COMMAND, IDOK, 0);
        return TRUE;
    }
    // The graph reports a drag or a keyboard edit with EQN_CHANGED (see EqualizerControl.cpp).
    if (id == IDC_EQ_GRAPH && code == EQN_CHANGED) {
        SyncPreset(dlg, CurrentEq(dlg));
        Changed(dlg);
        return TRUE;
    }
    if (id == IDC_NAME && code == CBN_SELENDOK) {
        RecallSelected(dlg);
        return TRUE;
    }
    if (code == CBN_SELCHANGE) {
        if (id == IDC_EQ_BANDS) {
            const int index = Selected(dlg, id);
            if (index < 0 || index >= static_cast<int>(maximus_eq::kBandCounts.size())) return FALSE;
            // Changing the band count resamples the existing curve to the new set of centre frequencies.
            const auto eq = CurrentEq(dlg);
            const int bands = maximus_eq::kBandCounts[index];
            if (eq.bands != bands) {
                DisplayEq(dlg, maximus_eq::resample(eq, bands));
                Changed(dlg);
            }
        } else if (id == IDC_EQ_PRESET) ApplyPreset(dlg);
        else if (id == IDC_PROFILE) Changed(dlg);
        else return FALSE;
        return TRUE;
    }
    if (code != BN_CLICKED) return FALSE;
    switch (id) {
    case IDC_EQ_MANUAL_VIEW:
    case IDC_EQ_AUTO_VIEW:
        SelectEqView(dlg, id == IDC_EQ_AUTO_VIEW);
        return TRUE;
    case IDC_EFFECTS:
        SendMessageW(GetParent(dlg), WM_COMMAND, IDD_EFFECTS, 0);
        return TRUE;
    case IDC_EQ_ENABLED: {
        auto eq = CurrentEq(dlg);
        eq.enabled = IsDlgButtonChecked(dlg, IDC_EQ_ENABLED) == BST_CHECKED;
        SendDlgItemMessageW(dlg, IDC_EQ_GRAPH, EQM_SETCURVE, 0, reinterpret_cast<LPARAM>(&eq));
        Changed(dlg);
        return TRUE;
    }
    case IDC_EQ_RESET: {
        const auto eq = CurrentEq(dlg);
        DisplayEq(dlg, MaximusEqualizer{IsDlgButtonChecked(dlg, IDC_EQ_ENABLED) == BST_CHECKED, eq.bands, {}});
        Notice(dlg, Tr(L"Equalizer set to flat."));
        Changed(dlg);
        return TRUE;
    }
    case IDC_SAVE:
    case IDC_RECALL:
    case IDC_DELETE:
    case IDC_EDIT_PROFILE:
        return ProfileCommand(dlg, id);
    default:
        return FALSE;
    }
}
} // namespace maximus_studio::pages
