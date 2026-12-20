// Effects page of the studio: a row per creative effect (distortion, bit crusher, phaser, flanger, chorus, tremolo,
// echo) with a check box for the output, a check box for the microphone, an amount slider and a colour slider.
// The slider values and routing masks live in the settings struct (sound.fx); ShowEffects fills the page from it
// and CollectEffects reads it back. Everything runs on the UI thread; changes are autosaved through Changed.
#include "StudioPages.h"
#include "StudioLayout.h"
#include "OutputOptionsDialog.h"
#include <cmath>

namespace maximus_studio::pages {
namespace {

// Value of the "Setting" slider in the effect's own unit (formulas from EffectRack.h).
// The slider is 0..100 and every unit uses a logarithmic sweep: base * ratio^(slider / 100), so one slider step is
// the same percentage change at any position. The text uses the decimal point of the UI language.
std::wstring EffectColorText(int effect, int color) {
    const double c = color / 100.0;
    wchar_t text[24]{};
    switch (effect) {
    case MAXIMUS_FX_DISTORTION: swprintf_s(text, L"%.1f kHz", 1.5 * std::pow(8.0, c)); break;
    case MAXIMUS_FX_BITCRUSH:   swprintf_s(text, L"%.0f kHz", 2.0 * std::pow(12.0, c)); break;
    case MAXIMUS_FX_PHASER:     swprintf_s(text, L"%.2f Hz", 0.05 * std::pow(100.0, c)); break;
    case MAXIMUS_FX_FLANGER:    swprintf_s(text, L"%.2f Hz", 0.05 * std::pow(40.0, c)); break;
    case MAXIMUS_FX_CHORUS:     swprintf_s(text, L"%.2f Hz", 0.1 * std::pow(30.0, c)); break;
    case MAXIMUS_FX_TREMOLO:    swprintf_s(text, L"%.1f Hz", 1.5 * std::pow(8.0, c)); break;
    default:                    swprintf_s(text, L"%.0f ms", 60.0 * std::pow(20.0, c)); break;
    }
    if (DecimalPoint() != L'.') std::replace(std::begin(text), std::end(text), L'.', DecimalPoint());
    return text;
}

// An effect is active when it is routed to the output or to the microphone; the other controls of its row are only
// enabled then.
bool EffectRouted(HWND dlg, int effect) {
    return IsDlgButtonChecked(dlg, IDC_FX_OUT + effect) == BST_CHECKED || IsDlgButtonChecked(dlg, IDC_FX_IN + effect) == BST_CHECKED;
}

// Refreshes the two value texts of a row and enables or disables its sliders.
void ShowEffectRow(HWND dlg, int effect) {
    SetDlgItemTextW(dlg, IDC_FX_AMOUNT_VALUE + effect, TrFormat(L"%d%%", SliderPos(dlg, IDC_FX_AMOUNT + effect)).c_str());
    SetDlgItemTextW(dlg, IDC_FX_COLOR_VALUE + effect, EffectColorText(effect, SliderPos(dlg, IDC_FX_COLOR + effect)).c_str());
    const bool on = EffectRouted(dlg, effect);
    for (const int id : {IDC_FX_AMOUNT, IDC_FX_AMOUNT_VALUE, IDC_FX_COLOR, IDC_FX_COLOR_VALUE})
        EnableWindow(GetDlgItem(dlg, id + effect), on);
}

// Row index of a control id: control ids of each kind are consecutive, one per effect, starting at the given base.
// Returns -1 when the id belongs to none of the bases.
int EffectOf(int id, std::initializer_list<int> bases) {
    for (const int base : bases) if (id >= base && id < base + MAXIMUS_FX_COUNT) return id - base;
    return -1;
}
}

// Fills every control from the settings. Quiet keeps the programmatic updates from being taken as user changes.
void ShowEffects(HWND dlg, const Composition& scene) {
    const Quiet quiet(dlg);
    const auto& fx = scene.sound.fx;
    for (int i = 0; i < MAXIMUS_FX_COUNT; ++i) {
        CheckDlgButton(dlg, IDC_FX_OUT + i, (fx.output_mask >> i) & 1u ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_FX_IN + i, (fx.input_mask >> i) & 1u ? BST_CHECKED : BST_UNCHECKED);
        SendDlgItemMessageW(dlg, IDC_FX_AMOUNT + i, TBM_SETPOS, TRUE, fx.amount[i]);
        SendDlgItemMessageW(dlg, IDC_FX_COLOR + i, TBM_SETPOS, TRUE, fx.color[i]);
        ShowEffectRow(dlg, i);
    }
}

// Dialog procedure of the page. Routing an effect on while its amount is 0 sets amount and colour to 50 %, so that
// switching it on is audible straight away.
INT_PTR CALLBACK EffectsProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        for (int i = 0; i < MAXIMUS_FX_COUNT; ++i) {
            SetupSlider(dlg, IDC_FX_AMOUNT + i, 0, 100, 10);
            SetupSlider(dlg, IDC_FX_COLOR + i, 0, 100, 10);
        }
        layout::Install(dlg, IDD_EFFECTS);
        return TRUE;
    }
    if (message == WM_HSCROLL) {
        const int effect = EffectOf(SliderOf(lParam), {IDC_FX_AMOUNT, IDC_FX_COLOR});
        if (effect < 0) return FALSE;
        ShowEffectRow(dlg, effect);
        Changed(dlg);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    const int id = LOWORD(wParam);
    const int code = HIWORD(wParam);
    if (id == IDOK) SendMessageW(GetParent(dlg), WM_COMMAND, IDOK, 0);
    else if (code == BN_CLICKED && id == IDC_PREAMP_LINK) SendMessageW(GetParent(dlg), WM_COMMAND, IDD_MIXER, 0);
    else if (code == BN_CLICKED && id == IDC_OUTPUT_LINK) ShowOutputOptions(dlg);
    else if (code == BN_CLICKED && id == IDC_NEUTRAL) {
        ShowEffects(dlg, Composition{}); // the preamp (Mixer) and listening space (Spatial sound) are left untouched
        Changed(dlg);
    } else if (const int effect = EffectOf(id, {IDC_FX_OUT, IDC_FX_IN}); code == BN_CLICKED && effect >= 0) {
        if (EffectRouted(dlg, effect) && SliderPos(dlg, IDC_FX_AMOUNT + effect) == 0) {
            SendDlgItemMessageW(dlg, IDC_FX_AMOUNT + effect, TBM_SETPOS, TRUE, 50);
            SendDlgItemMessageW(dlg, IDC_FX_COLOR + effect, TBM_SETPOS, TRUE, 50);
        }
        ShowEffectRow(dlg, effect);
        Changed(dlg);
    } else return FALSE;
    return TRUE;
}

// Masks and sliders of the creative effects; the tube fields of sound.fx stay the preamp's (CollectPreamp).
bool CollectEffects(HWND dlg, Composition& scene) {
    auto& fx = scene.sound.fx;
    fx.output_mask = 0;
    fx.input_mask = 0;
    for (int i = 0; i < MAXIMUS_FX_COUNT; ++i) {
        if (IsDlgButtonChecked(dlg, IDC_FX_OUT + i) == BST_CHECKED) fx.output_mask |= static_cast<uint8_t>(1u << i);
        if (IsDlgButtonChecked(dlg, IDC_FX_IN + i) == BST_CHECKED) fx.input_mask |= static_cast<uint8_t>(1u << i);
        fx.amount[i] = static_cast<uint8_t>(std::clamp(SliderPos(dlg, IDC_FX_AMOUNT + i), 0, 100));
        fx.color[i] = static_cast<uint8_t>(std::clamp(SliderPos(dlg, IDC_FX_COLOR + i), 0, 100));
    }
    return true;
}
}
