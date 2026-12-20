// Preamp section of the Mixer page: input and output gain (dB), pitch shift (semitones), the tube model chosen for the
// output and for the microphone, and the fine tube knobs (drive, bias, latency). The functions are called from the
// Mixer and StudioWindow code on the UI thread: Initialize once at dialog creation, Show to fill the controls from a
// Composition, Collect to read them back into it, and PreampMessage to handle slider and combo notifications.
#include "StudioPages.h"
#include <cmath>

namespace maximus_studio::pages {
namespace {

// Gain and pitch sliders: control id, value label id, range, page size, the MaximusSoundSettings member they edit and
// how the value is printed. Gain is in whole dB (-18..+12), pitch in whole semitones (one octave each way).
constexpr SoundSlider kPreampSliders[] = {
    {IDC_OUT_GAIN, IDC_OUT_GAIN_VALUE, -18, 12, 3, &MaximusSoundSettings::output_gain_db, Unit::Decibel},
    {IDC_IN_GAIN, IDC_IN_GAIN_VALUE, -18, 12, 3, &MaximusSoundSettings::input_gain_db, Unit::Decibel},
    {IDC_OUT_PITCH, IDC_OUT_PITCH_VALUE, -12, 12, 12, &MaximusSoundSettings::output_pitch, Unit::Semitone},
    {IDC_IN_PITCH, IDC_IN_PITCH_VALUE, -12, 12, 12, &MaximusSoundSettings::input_pitch, Unit::Semitone},
};

// Fine tube settings: drive and bias relative to the chosen model, latency in milliseconds.
enum class Tube { Drive, Bias, Delay };
// One fine-tube slider: slider id, value label id, whether it belongs to the microphone (input) or the output chain,
// and which knob of MaximusPreampTuning it edits.
struct TubeSlider { int id, value; bool input; Tube knob; };
constexpr TubeSlider kTubeSliders[] = {
    {IDC_OUT_DRIVE, IDC_OUT_DRIVE_VALUE, false, Tube::Drive}, {IDC_IN_DRIVE, IDC_IN_DRIVE_VALUE, true, Tube::Drive},
    {IDC_OUT_BIAS, IDC_OUT_BIAS_VALUE, false, Tube::Bias},    {IDC_IN_BIAS, IDC_IN_BIAS_VALUE, true, Tube::Bias},
    {IDC_OUT_DELAY, IDC_OUT_DELAY_VALUE, false, Tube::Delay}, {IDC_IN_DELAY, IDC_IN_DELAY_VALUE, true, Tube::Delay},
};
// Combo box entries, in the same order as the MaximusPreampModel enum (index 0 is the clean bypass). Only descriptive
// names are marked for translation; the tube type numbers are used as they are.
constexpr const wchar_t* kTubeNames[MAXIMUS_PREAMP_COUNT] = {
    TrNoop(L"Clean (no tube)"), L"12AU7 / ECC82", L"12AT7 / ECC81", L"12AX7 / ECC83", L"12AY7 / 6072",
    TrNoop(L"5751 (soft 12AX7)"), L"ECC88 / 6922", L"EF86 (pentode)", TrNoop(L"6V6 (power)"), TrNoop(L"6L6GC (power)"),
    L"EL84 / 6BQ5", L"EL34 / 6CA7", L"KT88 / 6550", L"300B (triode)"};

const TubeSlider* FindTube(int id) {
    const auto found = std::find_if(std::begin(kTubeSliders), std::end(kTubeSliders), [id](const TubeSlider& s) { return s.id == id; });
    return found == std::end(kTubeSliders) ? nullptr : found;
}

// Reads the knob a slider edits out of the stored tuning (drive and bias in -100..100, latency in milliseconds).
int TubeValue(const MaximusPreampTuning& t, Tube knob) { return knob == Tube::Drive ? t.drive : knob == Tube::Bias ? t.bias : t.delay_ms; }

// Value label: drive is a gain factor of 4 to the power v/100 (x0.25 .. x4), bias a factor of 1 + v/100 (x0 .. x2),
// latency plain milliseconds. The decimal separator follows the user locale.
std::wstring TubeText(Tube knob, int v) {
    wchar_t text[16]{};
    if (knob == Tube::Delay) swprintf_s(text, L"%d ms", v);
    else swprintf_s(text, L"\u00D7%.2f", knob == Tube::Drive ? std::pow(4.0, v / 100.0) : 1.0 + v / 100.0);
    if (DecimalPoint() != L'.') std::replace(std::begin(text), std::end(text), L'.', DecimalPoint());
    return text;
}

// Drive and bias only act on a real tube (not "Clean").
void ShowTubes(HWND dlg) {
    for (const auto& slider : kTubeSliders) {
        SetDlgItemTextW(dlg, slider.value, TubeText(slider.knob, SliderPos(dlg, slider.id)).c_str());
        const bool on = slider.knob == Tube::Delay || Selected(dlg, slider.input ? IDC_IN_TUBE : IDC_OUT_TUBE) > MAXIMUS_PREAMP_CLEAN;
        EnableWindow(GetDlgItem(dlg, slider.id), on);
        EnableWindow(GetDlgItem(dlg, slider.value), on);
    }
}

// Builds the tuning of one chain (microphone or output) from its three sliders, clamped to what the engine accepts.
MaximusPreampTuning CollectTube(HWND dlg, bool input) {
    MaximusPreampTuning t{};
    for (const auto& slider : kTubeSliders) {
        if (slider.input != input) continue;
        const int v = SliderPos(dlg, slider.id);
        if (slider.knob == Tube::Drive) t.drive = static_cast<int8_t>(std::clamp(v, -100, 100));
        else if (slider.knob == Tube::Bias) t.bias = static_cast<int8_t>(std::clamp(v, -100, 100));
        else t.delay_ms = static_cast<uint8_t>(std::clamp(v, 0, static_cast<int>(MAXIMUS_PREAMP_MAX_DELAY_MS)));
    }
    return t;
}
}

// Sets slider ranges and page sizes and fills the two tube combo boxes; called once when the Mixer page is created.
void InitializePreamp(HWND dlg) {
    for (const auto& slider : kPreampSliders) SetupSlider(dlg, slider.id, slider.min, slider.max, slider.step);
    for (const auto& slider : kTubeSliders) {
        if (slider.knob == Tube::Delay) SetupSlider(dlg, slider.id, 0, MAXIMUS_PREAMP_MAX_DELAY_MS, 10);
        else SetupSlider(dlg, slider.id, -100, 100, 25);
    }
    for (const int id : {IDC_OUT_TUBE, IDC_IN_TUBE})
        for (const auto label : kTubeNames) AddItem(dlg, id, Tr(label));
}

// Fills every control from the composition. The Quiet guard keeps these programmatic changes from triggering an autosave.
void ShowPreamp(HWND dlg, const Composition& scene) {
    if (!dlg) return;
    const Quiet quiet(dlg);
    const auto& s = scene.sound;
    SendDlgItemMessageW(dlg, IDC_OUT_TUBE, CB_SETCURSEL, maximus_settings::OutputPreamp(scene.preamps), 0);
    SendDlgItemMessageW(dlg, IDC_IN_TUBE, CB_SETCURSEL, maximus_settings::InputPreamp(scene.preamps), 0);
    ShowSliders(dlg, kPreampSliders, s);
    for (const auto& slider : kTubeSliders)
        SendDlgItemMessageW(dlg, slider.id, TBM_SETPOS, TRUE, TubeValue(slider.input ? s.fx.input_preamp : s.fx.output_preamp, slider.knob));
    ShowTubes(dlg);
}

// Writes the controls into the composition; fails (after telling the user) when a tube combo has no selection.
// A missing page (dlg is null) is not an error: there is nothing to collect.
bool CollectPreamp(HWND dlg, Composition& scene) {
    if (!dlg) return true;
    const int output = Selected(dlg, IDC_OUT_TUBE);
    const int input = Selected(dlg, IDC_IN_TUBE);
    if (output < 0 || input < 0) { Notice(dlg, Tr(L"Select a preamp for the output and the mic.")); return false; }
    auto& sound = scene.sound;
    scene.preamps = maximus_settings::PreampPair(static_cast<DWORD>(output), static_cast<DWORD>(input));
    for (const auto& slider : kPreampSliders) sound.*slider.field = SliderPos(dlg, slider.id);
    sound.fx.output_preamp = CollectTube(dlg, false);
    sound.fx.input_preamp = CollectTube(dlg, true);
    return true;
}

// Handles slider moves, tube selection changes and the reset button of the Mixer page. Returns true when the message
// belonged to a preamp control, so the caller does not process it further; every handled change schedules an autosave.
bool PreampMessage(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_HSCROLL) {
        const int id = SliderOf(lParam);
        if (const auto* slider = FindSlider(kPreampSliders, id)) ShowSliderValue(dlg, *slider, SliderPos(dlg, id));
        else if (FindTube(id)) ShowTubes(dlg);
        else return false;
        Changed(dlg);
        return true;
    }
    if (message != WM_COMMAND) return false;
    const int id = LOWORD(wParam);
    const int code = HIWORD(wParam);
    if (code == CBN_SELCHANGE && (id == IDC_OUT_TUBE || id == IDC_IN_TUBE)) ShowTubes(dlg);
    else if (code == BN_CLICKED && id == IDC_PREAMP_RESET) ShowPreamp(dlg, Composition{});
    else return false;
    Changed(dlg);
    return true;
}
}
