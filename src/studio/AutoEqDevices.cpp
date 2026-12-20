// Measured-device store and dialogs of Auto EQ (studio side, Windows only).
// Part 1: saved measurements of a headphone or speaker, one registry key per device name under
// HKCU\Software\MaximusAudio\AutoEqDevicesV1 (a fixed-size binary record, validated on every read and write).
// Part 2: the Measured device dialog (ChooseDevice) and the smaller test dialog (ShowTest), which share DeviceProc.
// The dialogs run on the UI thread; anything that waits for a driver (format probing, tones, microphone sampling)
// runs on a short-lived worker thread that fills a Job, and a 100 ms timer on the dialog polls it.
#include "AutoEqMeasurement.h"
#include "AutoEqWorkflow.h"
#include "StudioPages.h"
#include <memory>
#include <optional>
#include <system_error>
#include <thread>

namespace maximus_studio::measurement {
namespace {
// ---- Saved device measurements (registry) ----
constexpr wchar_t kDevices[] = L"Software\\MaximusAudio\\AutoEqDevicesV1";
constexpr size_t kMaxName = autoeq::kMaxDeviceName, kMaxBands = 64;
// On-disk layout of the Measurement value: the design rate in Hz, the number of bands used, then fixed arrays
// of band frequencies (Hz) and levels (dB). The whole struct is stored, so its size is part of the format.
struct Record {
    DWORD rate, count;
    double hz[kMaxBands], db[kMaxBands];
};
bool ValidName(const std::wstring& name) { return autoeq::ValidDeviceName(name); }
// Sanity check shared by reads and writes: a design rate of 8 to 768 kHz, between kMinPoints and kMaxBands finite
// points, strictly increasing frequencies from 20 Hz up to 0.45 of the rate (kept clear of Nyquist).
bool Valid(const Device& d) {
    const auto& c = d.response;
    if (d.rate < 8000 || d.rate > 768000 || c.hz.size() < maximus_autoeq::kMinPoints ||
        c.hz.size() > kMaxBands || c.hz.size() != c.db.size()) return false;
    for (size_t i = 0; i < c.hz.size(); ++i)
        if (!std::isfinite(c.db[i]) || !std::isfinite(c.hz[i]) || c.hz[i] < 20 || c.hz[i] > 0.45 * d.rate ||
            (i && c.hz[i] <= c.hz[i - 1])) return false;
    return true;
}
std::wstring Path(const std::wstring& name) { return std::wstring(kDevices) + L"\\" + name; }
}

// Stores a new device under its name. ERROR_ALREADY_EXISTS means the name is taken: an existing measurement is
// never overwritten, and a failed write removes the half-created key.
LSTATUS CreateDevice(const std::wstring& name, const Device& device) {
    // Only clean names (NFC, single spaces): "Café" typed composed or decomposed is one device, not two keys.
    if (!ValidName(name) || autoeq::CleanDeviceName(name) != name || !Valid(device)) return ERROR_INVALID_DATA;
    Record record{device.rate, static_cast<DWORD>(device.response.hz.size())};
    std::ranges::copy(device.response.hz, record.hz);
    std::ranges::copy(device.response.db, record.db);
    HKEY key{};
    DWORD action{};
    const auto path = Path(name);
    LSTATUS st = RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, &action);
    if (st) return st;
    st = action == REG_CREATED_NEW_KEY ? RegSetValueExW(key, L"Measurement", 0, REG_BINARY,
        reinterpret_cast<const BYTE*>(&record), sizeof(record)) : ERROR_ALREADY_EXISTS;
    RegCloseKey(key);
    if (st && action == REG_CREATED_NEW_KEY) RegDeleteKeyW(HKEY_CURRENT_USER, path.c_str());
    return st;
}

// Loads and re-validates a saved device; `device` is left untouched on any failure (damaged or edited registry data).
LSTATUS ReadDevice(const std::wstring& name, Device& device) {
    if (!ValidName(name)) return ERROR_INVALID_NAME;
    Record record{};
    DWORD bytes = sizeof(record);
    const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER, Path(name).c_str(), L"Measurement", RRF_RT_REG_BINARY,
                                    nullptr, &record, &bytes);
    if (st) return st;
    if (bytes != sizeof(record) || record.count > kMaxBands) return ERROR_INVALID_DATA;
    Device read{record.rate};
    read.response.hz.assign(record.hz, record.hz + record.count);
    read.response.db.assign(record.db, record.db + record.count);
    if (!Valid(read)) return ERROR_INVALID_DATA;
    device = std::move(read);
    return ERROR_SUCCESS;
}

// Names of the saved devices in the user locale order. A missing parent key just means none were saved yet.
LSTATUS ListDevices(std::vector<std::wstring>& names) {
    HKEY key{};
    LSTATUS st = RegOpenKeyExW(HKEY_CURRENT_USER, kDevices, 0, KEY_ENUMERATE_SUB_KEYS, &key);
    if (st == ERROR_FILE_NOT_FOUND) { names.clear(); return ERROR_SUCCESS; }
    if (st) return st;
    std::vector<std::wstring> found;
    for (DWORD i = 0;; ++i) {
        wchar_t name[kMaxName + 1];
        DWORD length = ARRAYSIZE(name);
        st = RegEnumKeyExW(key, i, name, &length, nullptr, nullptr, nullptr, nullptr);
        if (st) break;
        found.emplace_back(name, length);
    }
    RegCloseKey(key);
    if (st != ERROR_NO_MORE_ITEMS) return st;
    autoeq::SortNames(found);
    names = std::move(found);
    return ERROR_SUCCESS;
}

namespace {
// ---- Measurement dialogs ----
// What the worker thread does: inspect the output formats, play a tone, check the microphone, or measure the response.
enum class Action { Formats, Output, Microphone, Response };
// Shared between the dialog (UI thread) and its worker thread through a shared_ptr, so the worker can finish after the
// dialog is gone. The worker fills the result fields and sets done last; the UI reads them only once done is set.
struct Job {
    std::atomic_bool cancel{}, done{};
    std::atomic_int percent{};
    Action action{};
    float peak{};
    Take result = Take::AudioError;
    HRESULT error = E_FAIL;
    AudioQuality quality;
    Device measured;
};
// State of one dialog instance. In test mode (e.test set) the dialog only plays or records a probe and, for the
// response test, hands the measurement back; otherwise it also saves and recalls named devices.
// draft = the fresh measurement not saved yet, recalled = the saved device selected in the list.
struct Editor {
    Device result;
    std::wstring name;
    const maximus_autoeq::Curve* loaded{};
    DWORD designRate{};
    DWORD probedRate{};
    std::vector<std::wstring> saved;
    std::vector<Endpoint> outputs, inputs;
    std::shared_ptr<Job> job;
    Device draft;
    Device recalled;
    std::optional<Test> test;
    pages::DialogLook look;
};
int Index(HWND dlg, int id) { return pages::Selected(dlg, id); }
// Enables or disables every control from the current state: nothing is clickable while a job runs, and the saved-device
// choice at index 0 (a new device) is the only one that allows naming, picking devices and sampling.
void Update(HWND dlg, const Editor& e) {
    const bool idle = !e.job, fresh = Index(dlg, IDC_MD_SAVED) == 0;
    const bool output = Index(dlg, IDC_MD_OUTPUT) >= 0, mic = Index(dlg, IDC_MD_MIC) >= 0;
    if (e.test) {
        SetDlgItemTextW(dlg, IDCANCEL, idle ? Tr(L"Close") : Tr(L"Cancel"));
        EnableWindow(GetDlgItem(dlg, IDC_MD_OUTPUT), idle && *e.test != Test::Microphone);
        EnableWindow(GetDlgItem(dlg, IDC_MD_MIC), idle && *e.test != Test::Output);
        EnableWindow(GetDlgItem(dlg, IDC_MD_SAMPLE), idle && (output || *e.test == Test::Microphone)
                                                          && (mic || *e.test == Test::Output));
        EnableWindow(GetDlgItem(dlg, IDOK), idle && *e.test == Test::Response && !e.draft.response.empty());
        return;
    }
    EnableWindow(GetDlgItem(dlg, IDC_MD_SAVED), idle);
    for (int id : {IDC_MD_NAME, IDC_MD_OUTPUT, IDC_MD_MIC}) EnableWindow(GetDlgItem(dlg, id), idle && fresh);
    EnableWindow(GetDlgItem(dlg, IDC_MD_PROBE), idle && fresh && output);
    EnableWindow(GetDlgItem(dlg, IDC_MD_SAMPLE), idle && fresh && output && mic);
    EnableWindow(GetDlgItem(dlg, IDC_MD_USE_CURVE), idle && fresh && e.loaded && !e.loaded->empty());
    EnableWindow(GetDlgItem(dlg, IDOK), idle && (fresh ? !e.draft.response.empty() && GetWindowTextLengthW(GetDlgItem(dlg, IDC_MD_NAME))
                                                       : !e.recalled.response.empty()));
    SetDlgItemTextW(dlg, IDOK, fresh ? Tr(L"Save and use") : Tr(L"Use measurement"));
}
std::wstring Summary(const Device& device) {
    return TrFormat(L"%u bands, %.0f to %.0f Hz. Design rate: %lu Hz.",
        static_cast<unsigned>(device.response.hz.size()), device.response.hz.front(), device.response.hz.back(), device.rate);
}
// Fills a combo box with endpoint names and preselects the Windows default device (none if no default is listed).
void Endpoints(HWND dlg, int id, const std::vector<Endpoint>& endpoints) {
    int current = -1;
    for (size_t i = 0; i < endpoints.size(); ++i) {
        pages::AddItem(dlg, id, endpoints[i].name.c_str());
        if (endpoints[i].isDefault) current = static_cast<int>(i);
    }
    SendDlgItemMessageW(dlg, id, CB_SETCURSEL, current, 0);
}
// Starts the worker thread for one action and arms the 100 ms polling timer (timer id 1). The thread captures only
// copies of the endpoint ids and the shared Job, never a window handle, and initializes COM for itself.
void Start(HWND dlg, Editor& e, Action action) {
    const int o = Index(dlg, IDC_MD_OUTPUT), m = Index(dlg, IDC_MD_MIC);
    const bool output = action != Action::Microphone, input = action == Action::Response || action == Action::Microphone;
    if (e.job || (output && (o < 0 || static_cast<size_t>(o) >= e.outputs.size())) ||
        (input && (m < 0 || static_cast<size_t>(m) >= e.inputs.size()))) return;
    const auto job = std::make_shared<Job>();
    job->action = action;
    if (!SetTimer(dlg, 1, 100, nullptr)) { pages::Report(dlg, Tr(L"Sampling the device"), GetLastError()); return; }
    try {
        std::thread([job, output = output ? e.outputs[o].id : std::wstring{}, mic = input ? e.inputs[m].id : std::wstring{}] {
            job->error = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (SUCCEEDED(job->error)) {
                try {
                    switch (job->action) {
                    case Action::Formats: job->quality = InspectQuality(output); break;
                    case Action::Output: job->result = TestOutput(output, job->cancel, job->error); break;
                    case Action::Microphone: job->result = TestMicrophone(mic, job->cancel, job->peak, job->error); break;
                    case Action::Response: job->result = Sample(output, mic, job->cancel, job->percent, job->measured, job->error); break;
                    }
                } catch (const std::bad_alloc&) { job->error = E_OUTOFMEMORY; }
                CoUninitialize();
            }
            job->done = true;
        }).detach(); // Never retain a dialog handle while waiting for a driver.
    } catch (const std::system_error& ex) {
        KillTimer(dlg, 1);
        pages::Report(dlg, Tr(L"Sampling the device"), ex.code().value());
        return;
    }
    e.job = job;
    if (action == Action::Response) e.draft = {};
    SetDlgItemTextW(dlg, IDC_MD_STATUS, action == Action::Formats ? Tr(L"Checking output formats…") :
        action == Action::Output ? Tr(L"Playing the test tone…") :
        action == Action::Microphone ? Tr(L"Speak now. Checking the microphone level…") : Tr(L"Sampling…"));
    Update(dlg, e);
}
// Timer callback on the UI thread: shows progress while the worker runs, then turns its outcome into the status line
// and keeps the measurement as the draft when it succeeded.
void Tick(HWND dlg, Editor& e) {
    const auto job = e.job;
    if (!job) return;
    if (!job->done) {
        if (job->action == Action::Response) SetDlgItemTextW(dlg, IDC_MD_STATUS, TrFormat(L"Sampling: %d%%", job->percent.load()).c_str());
        return;
    }
    KillTimer(dlg, 1);
    e.job.reset();
    std::wstring text;
    if (FAILED(job->error) && job->action == Action::Output)
        text = TrFormat(L"Output unavailable (0x%08lX). Check the selected device.", static_cast<unsigned long>(job->error));
    else if (FAILED(job->error)) text = TrFormat(L"Audio unavailable (0x%08lX). Check the devices and microphone permissions.", static_cast<unsigned long>(job->error));
    else if (job->action == Action::Formats) {
        text = QualityText(job->quality);
        const DWORD rate = job->quality.shared.hz;
        e.probedRate = rate >= 8000 && rate <= 768000 ? rate : 0;
    }
    else if (job->result == Take::Ok && job->action == Action::Output)
        text = Tr(L"Tone sent. If you heard nothing, check the output and its volume.");
    else if (job->result == Take::Ok && job->action == Action::Microphone)
        text = TrFormat(L"Microphone peak: %.1f dBFS.", 20.0 * std::log10(job->peak));
    else if (job->result == Take::PoorSignal && job->action == Action::Microphone)
        text = Tr(L"No microphone signal detected. Check mute and input selection.");
    else if (job->result == Take::Ok) {
        e.draft = std::move(job->measured);
        text = Summary(e.draft);
    } else if (job->result == Take::Clipped) text = Tr(L"Clipping detected. Reduce the microphone gain and repeat.");
    else if (job->result == Take::NoReference) text = Tr(L"Reference tone not detected. Check routing and microphone placement.");
    else if (job->result == Take::Discontinuity) text = Tr(L"Audio was interrupted. Repeat the measurement.");
    else text = Tr(L"Not enough stable bands above the noise. Check placement and repeat in a quiet room.");
    SetDlgItemTextW(dlg, IDC_MD_STATUS, text.c_str());
    Update(dlg, e);
}
// Dialog procedure for both dialogs (Measured device and the Test output / microphone / response test). The Editor
// arrives through WM_INITDIALOG and lives in DWLP_USER; closing the dialog cancels a running job.
INT_PTR CALLBACK DeviceProc(HWND dlg, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_INITDIALOG) {
        auto& e = *reinterpret_cast<Editor*>(l);
        SetWindowLongPtrW(dlg, DWLP_USER, l);
        TranslateDialog(dlg);
        if (!e.test) {
            pages::AddItem(dlg, IDC_MD_SAVED, Tr(L"New device"));
            for (const auto& name : e.saved) pages::AddItem(dlg, IDC_MD_SAVED, name.c_str());
            SendDlgItemMessageW(dlg, IDC_MD_SAVED, CB_SETCURSEL, 0, 0);
            SendDlgItemMessageW(dlg, IDC_MD_NAME, EM_SETLIMITTEXT, kMaxName, 0);
        } else {
            const auto test = *e.test;
            SetWindowTextW(dlg, test == Test::Response ? Tr(L"Measure response") :
                           test == Test::Output ? Tr(L"Test output") : Tr(L"Test microphone"));
            const wchar_t* hint = test == Test::Output ? Tr(L"Start at low volume. Play a brief 1 kHz tone on this output. No microphone is used.") :
                test == Test::Microphone ? Tr(L"Speak during the two-second test. Only the peak level is kept. No sound is played.") :
                Tr(L"Start at low volume. Use a measurement microphone at the listening position or a coupler for headphones. The test plays tones and measures their response.");
            SetDlgItemTextW(dlg, IDC_MD_HINT, hint);
            ShowWindow(GetDlgItem(dlg, IDOK), test == Test::Response ? SW_SHOW : SW_HIDE);
        }
        e.look.Attach(dlg); // the caption is the title: after it is set
        if (e.test != Test::Microphone) e.outputs = EnumerateEndpoints();
        if (e.test != Test::Output) e.inputs = EnumerateInputs();
        Endpoints(dlg, IDC_MD_OUTPUT, e.outputs);
        Endpoints(dlg, IDC_MD_MIC, e.inputs);
        if (e.test && e.test != Test::Microphone && e.outputs.empty()) SetDlgItemTextW(dlg, IDC_MD_STATUS, Tr(L"No active audio output."));
        else if (e.test && e.test != Test::Output && e.inputs.empty()) SetDlgItemTextW(dlg, IDC_MD_STATUS, Tr(L"No active microphone."));
        else if (!e.test && (e.outputs.empty() || e.inputs.empty())) SetDlgItemTextW(dlg, IDC_MD_STATUS, Tr(L"Sampling requires an active output and microphone. Saved measurements remain available."));
        Update(dlg, e);
        return TRUE;
    }
    auto* e = reinterpret_cast<Editor*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (!e) return FALSE;
    if (e->look.Handle(dlg, message, w, l)) return TRUE;
    if (message == WM_TIMER && w == 1) { Tick(dlg, *e); return TRUE; }
    if (message == WM_DESTROY) { if (e->job) e->job->cancel = true; return FALSE; }
    if (message != WM_COMMAND) return FALSE;
    const int id = LOWORD(w), code = HIWORD(w);
    if (id == IDCANCEL) EndDialog(dlg, IDCANCEL);
    else if (e->job) return TRUE;
    else if (e->test && id == IDC_MD_SAMPLE) {
        Start(dlg, *e, *e->test == Test::Output ? Action::Output : *e->test == Test::Microphone ? Action::Microphone : Action::Response);
    } else if (e->test && id == IDOK) {
        if (*e->test == Test::Response && !e->draft.response.empty()) {
            e->result = std::move(e->draft);
            EndDialog(dlg, IDOK);
        }
    }
    else if (id == IDC_MD_SAVED && code == CBN_SELCHANGE) {
        e->recalled = {};
        const int i = Index(dlg, IDC_MD_SAVED);
        if (i > 0 && static_cast<size_t>(i) <= e->saved.size()) {
            const LSTATUS st = ReadDevice(e->saved[i - 1], e->recalled);
            if (st) pages::Report(dlg, Tr(L"Reading the device measurement"), st);
        }
        const auto& shown = i == 0 ? e->draft : e->recalled;
        SetDlgItemTextW(dlg, IDC_MD_STATUS, shown.response.empty() ? L"" : Summary(shown).c_str());
        Update(dlg, *e);
    } else if ((id == IDC_MD_OUTPUT || id == IDC_MD_MIC) && code == CBN_SELCHANGE) {
        e->draft = {};
        if (id == IDC_MD_OUTPUT) e->probedRate = 0;
        SetDlgItemTextW(dlg, IDC_MD_STATUS, L"");
        Update(dlg, *e);
    } else if (id == IDC_MD_NAME && code == EN_CHANGE) Update(dlg, *e);
    else if (id == IDC_MD_USE_CURVE && e->loaded && !e->loaded->empty()) {
        // Bound the saved record, without filling bands outside the actually measured range.
        const DWORD rate = e->probedRate ? e->probedRate : e->designRate;
        const auto& src = *e->loaded;
        const double lo = std::max(20.0, src.hz.front());
        const double hi = std::min({20000.0, 0.45 * rate, src.hz.back()});
        e->draft = {};
        const auto begin = std::lower_bound(src.hz.begin(), src.hz.end(), lo);
        const auto end = std::upper_bound(src.hz.begin(), src.hz.end(), hi);
        if (hi >= 2 * lo && end - begin >= static_cast<ptrdiff_t>(maximus_autoeq::kMinPoints)) {
            e->draft.rate = rate;
            auto& curve = e->draft.response;
            // More points than a record holds: resample on a logarithmic grid (equal ratio steps) of kMaxBands points.
            if (static_cast<size_t>(end - begin) <= kMaxBands) {
                curve.hz.assign(begin, end);
                curve.db.assign(src.db.begin() + (begin - src.hz.begin()), src.db.begin() + (end - src.hz.begin()));
            } else {
                for (size_t i = 0; i < kMaxBands; ++i) {
                    const double hz = i == kMaxBands - 1 ? hi : lo * std::pow(hi / lo, static_cast<double>(i) / (kMaxBands - 1));
                    curve.hz.push_back(hz);
                    curve.db.push_back(maximus_autoeq::Interpolate(src, hz));
                }
            }
        }
        if (!Valid(e->draft)) {
            e->draft = {};
            SetDlgItemTextW(dlg, IDC_MD_STATUS, Tr(L"The measurement range is not wide enough to optimize."));
        } else SetDlgItemTextW(dlg, IDC_MD_STATUS, Summary(e->draft).c_str());
        Update(dlg, *e);
    }
    else if (id == IDC_MD_PROBE || id == IDC_MD_SAMPLE) Start(dlg, *e, id == IDC_MD_PROBE ? Action::Formats : Action::Response);
    else if (id == IDOK) {
        int i = Index(dlg, IDC_MD_SAVED);
        std::wstring name;
        if (i == 0) {
            wchar_t buf[4 * kMaxName + 1]{};
            GetDlgItemTextW(dlg, IDC_MD_NAME, buf, ARRAYSIZE(buf));
            name = autoeq::CleanDeviceName(buf);
            if (!ValidName(name)) { SetDlgItemTextW(dlg, IDC_MD_STATUS, Tr(L"Enter a name without backslashes or leading or trailing spaces.")); return TRUE; }
            if (e->draft.response.empty()) return TRUE;
            const LSTATUS st = CreateDevice(name, e->draft);
            if (st == ERROR_ALREADY_EXISTS) { SetDlgItemTextW(dlg, IDC_MD_STATUS, Tr(L"This name already exists. Choose another name.")); return TRUE; }
            if (st) { pages::Report(dlg, Tr(L"Saving the device measurement"), st); return TRUE; }
            e->result = std::move(e->draft);
        } else if (i > 0 && static_cast<size_t>(i) <= e->saved.size()) {
            name = e->saved[i - 1];
            if (e->recalled.response.empty()) return TRUE;
            e->result = std::move(e->recalled);
        } else return TRUE;
        e->name = std::move(name);
        EndDialog(dlg, IDOK);
    } else return FALSE;
    return TRUE;
}
}

// Modal Measured device dialog: pick a saved device or measure a new one. True when `device` and `name` hold a
// measurement to use (a new one has been saved under that name).
bool ChooseDevice(HWND owner, const maximus_autoeq::Curve& loaded, DWORD designRate, Device& device, std::wstring& name) {
    Editor editor{.loaded = &loaded, .designRate = designRate};
    LSTATUS st = ListDevices(editor.saved);
    if (!st) {
        const auto r = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_MEASURE_DEVICE),
            GetAncestor(owner, GA_ROOT), DeviceProc, reinterpret_cast<LPARAM>(&editor));
        if (r == IDOK) {
            name = std::move(editor.name);
            device = std::move(editor.result);
            return true;
        }
        if (r == -1) st = GetLastError();
    }
    if (st) pages::Report(owner, Tr(L"Reading the device measurement"), st);
    return false;
}

// Modal test dialog. For Test::Response it returns the measured response in `device` (true); the output and
// microphone tests only report in the dialog and return false.
bool ShowTest(HWND owner, Test test, Device& device) {
    Editor editor{.test = test};
    const auto r = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_AUTOEQ_TEST),
        GetAncestor(owner, GA_ROOT), DeviceProc, reinterpret_cast<LPARAM>(&editor));
    if (r == -1) pages::Report(owner, Tr(L"Opening audio test"), GetLastError());
    if (r != IDOK) return false;
    device = std::move(editor.result);
    return true;
}
} // namespace maximus_studio::measurement
