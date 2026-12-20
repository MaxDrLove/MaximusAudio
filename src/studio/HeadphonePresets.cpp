// Headphone preset picker of the Auto EQ page (ChooseHeadphonePreset): a modal dialog with a live search box over
// a list of ready-made parametric EQ presets. Two catalogs can be browsed: the offline one embedded in the executable,
// and the online AutoEq index on GitHub, fetched on demand through RunTransfer (a cancellable transfer with progress).
// UI thread only. The chosen preset is parsed as an Equalizer APO filter list and handed back as a draft; the user
// still has to click Apply on the page.
#include "StudioPages.h"
#include "AutoEq.h"
#include "AutoEqCatalog.h"
#include "AutoEqWorkflow.h"
#include "Network.h"

namespace maximus_studio::pages {
namespace {

// One catalog entry. key is the folded name used by the search; offline entries carry their filter text (a view into
// the executable resource), online entries only a path and are downloaded when chosen.
struct Preset {
    std::wstring name, key, source;
    std::string_view filters; // Points into the executable's RCDATA.
    std::wstring path; // Online only, relative to AutoEq results.
};

// Dialog state. presets is the catalog being shown; alternate keeps the other one (online index or offline list) so
// switching back and forth does not download or parse again. query is the initial search text.
struct Picker {
    std::vector<Preset> presets;
    MaximusParametricEq& eq;
    std::wstring& notice;
    LSTATUS error = ERROR_SUCCESS;
    DialogLook look;
    std::vector<Preset> alternate;
    bool online = false;
    std::wstring query;
};

// Loads the offline catalog. Each resource row is: model name, tab, measurement source, tab, the filter lines.
// Any malformed row makes the whole table invalid.
LSTATUS ReadPresets(std::vector<Preset>& presets) {
    return ReadAutoEqRows(IDR_HEADPHONE_PRESETS, [&](std::string_view label, std::string_view fields) {
        const auto tab = fields.find('\t');
        if (!tab || tab == fields.npos || tab + 1 == fields.size()) return false;
        auto name = net::Utf8ToWide(label);
        auto source = net::Utf8ToWide(fields.substr(0, tab));
        if (name.empty() || source.empty()) return false;
        auto key = autoeq::PresetKey(name);
        presets.push_back({std::move(name), std::move(key), std::move(source), fields.substr(tab + 1)});
        return true;
    });
}

// The preset behind the selected list row. Each row stores its index in the catalog as item data.
const Preset* Selection(HWND dlg, const Picker& picker) {
    HWND list = GetDlgItem(dlg, IDC_HP_MODELS);
    const auto row = SendMessageW(list, LB_GETCURSEL, 0, 0);
    if (row == LB_ERR) return nullptr;
    const auto index = static_cast<size_t>(SendMessageW(list, LB_GETITEMDATA, row, 0));
    return index < picker.presets.size() ? &picker.presets[index] : nullptr;
}

// OK is only possible with a selection; the source of the measurement behind the preset is shown under the list.
void ShowSelection(HWND dlg, const Picker& picker) {
    const auto* preset = Selection(dlg, picker);
    EnableWindow(GetDlgItem(dlg, IDOK), preset != nullptr);
    SetDlgItemTextW(dlg, IDC_HP_SOURCE, preset ? TrFormat(L"Measurement: %ls", preset->source.c_str()).c_str() : L"");
}

// Rebuilds the list from the search box. Redrawing is switched off while thousands of rows are added, and a single
// match is selected automatically so Enter can take it at once.
void Filter(HWND dlg, Picker& picker) {
    wchar_t text[256]{};
    GetDlgItemTextW(dlg, IDC_HP_SEARCH, text, ARRAYSIZE(text));
    const std::vector<std::wstring> terms = autoeq::PresetTerms(text);
    HWND list = GetDlgItem(dlg, IDC_HP_MODELS);
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    unsigned count = 0;
    for (size_t i = 0; i < picker.presets.size(); ++i) {
        const auto& preset = picker.presets[i];
        if (!autoeq::PresetMatches(preset.key, terms)) continue;
        const auto row = SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(preset.name.c_str()));
        if (row < 0 || SendMessageW(list, LB_SETITEMDATA, row, i) == LB_ERR) {
            picker.error = ERROR_NOT_ENOUGH_MEMORY;
            EndDialog(dlg, IDCANCEL);
            return;
        }
        ++count;
    }
    if (count == 1) SendMessageW(list, LB_SETCURSEL, 0, 0);
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, nullptr, TRUE);
    SetDlgItemTextW(dlg, IDC_HP_COUNT, count ? TrFormat(L"Matching presets: %u", count).c_str() :
                                             Tr(L"No matching preset. Try a different brand or model."));
    ShowSelection(dlg, picker);
}

// Toggles between the offline and the online catalog. The online index is downloaded the first time only; a failed
// or cancelled download leaves the dialog on the current catalog (a cancel is not reported as an error).
void SwitchCatalog(HWND dlg, Picker& picker) {
    if (!picker.online && picker.alternate.empty()) {
        std::vector<autoeq::OnlinePreset> entries;
        const HRESULT hr = RunTransfer(dlg, Tr(L"Search online"), [&](net::TransferProgress& progress) {
            return autoeq::OnlineIndex(entries, progress.cancel);
        });
        if (FAILED(hr)) {
            if (hr != HRESULT_FROM_WIN32(ERROR_CANCELLED))
                SetDlgItemTextW(dlg, IDC_HP_COUNT, TrFormat(L"%ls: Windows error 0x%08lX.", Tr(L"Search online"), static_cast<unsigned long>(hr)).c_str());
            return;
        }
        for (auto& item : entries) {
            auto key = autoeq::PresetKey(item.name);
            picker.alternate.push_back({std::move(item.name), std::move(key), std::move(item.source), {}, std::move(item.path)});
        }
    }
    picker.online = !picker.online;
    picker.presets.swap(picker.alternate);
    SetDlgItemTextW(dlg, IDC_HP_ONLINE, picker.online ? Tr(L"Offline presets") : Tr(L"Search online"));
    Filter(dlg, picker);
}

// Dialog procedure. The Picker arrives through WM_INITDIALOG. OK (or a double click) fetches the filters of an online
// preset, parses them, and ends the dialog only when every line was understood: a partly supported preset is refused.
INT_PTR CALLBACK PickerProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        auto& picker = *reinterpret_cast<Picker*>(lParam);
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        TranslateDialog(dlg);
        picker.look.Attach(dlg);
        SendDlgItemMessageW(dlg, IDC_HP_SEARCH, EM_SETLIMITTEXT, 255, 0);
        HWND list = GetDlgItem(dlg, IDC_HP_MODELS);
        SendMessageW(list, LB_INITSTORAGE, picker.presets.size(), picker.presets.size() * 64);
        // The list box needs a horizontal extent (in pixels) to scroll long names: measure the widest one in the list font.
        if (HDC dc = GetDC(list)) {
            const auto old = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(list, WM_GETFONT, 0, 0)));
            LONG widest = 0;
            for (const auto& preset : picker.presets) {
                SIZE size{};
                if (GetTextExtentPoint32W(dc, preset.name.c_str(), static_cast<int>(preset.name.size()), &size))
                    widest = std::max(widest, size.cx);
            }
            SelectObject(dc, old);
            ReleaseDC(list, dc);
            SendMessageW(list, LB_SETHORIZONTALEXTENT, widest + 8, 0);
        }
        // Setting the text fires EN_CHANGE, which runs the first Filter; without a query the list is filled directly.
        if (!picker.query.empty()) SetDlgItemTextW(dlg, IDC_HP_SEARCH, picker.query.c_str());
        else Filter(dlg, picker);
        return TRUE;
    }
    auto* picker = reinterpret_cast<Picker*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (!picker) return FALSE;
    if (picker->look.Handle(dlg, message, wParam, lParam)) return TRUE;
    if (message != WM_COMMAND) return FALSE;
    const int id = LOWORD(wParam), code = HIWORD(wParam);
    if (id == IDC_HP_SEARCH && code == EN_CHANGE) Filter(dlg, *picker);
    else if (id == IDC_HP_ONLINE && code == BN_CLICKED) SwitchCatalog(dlg, *picker);
    else if (id == IDC_HP_MODELS && code == LBN_SELCHANGE) ShowSelection(dlg, *picker);
    else if (id == IDCANCEL) EndDialog(dlg, IDCANCEL);
    else if (id == IDOK || (id == IDC_HP_MODELS && code == LBN_DBLCLK)) {
        const auto* preset = Selection(dlg, *picker);
        if (!preset) return TRUE;
        std::string lines;
        if (!preset->path.empty()) {
            const HRESULT hr = RunTransfer(dlg, Tr(L"Load preset"), [&](net::TransferProgress& progress) {
                return autoeq::OnlineFilters(preset->path, lines, progress.cancel);
            });
            if (FAILED(hr)) {
                if (hr != HRESULT_FROM_WIN32(ERROR_CANCELLED))
                    SetDlgItemTextW(dlg, IDC_HP_COUNT, TrFormat(L"%ls: Windows error 0x%08lX.", Tr(L"Load preset"), static_cast<unsigned long>(hr)).c_str());
                return TRUE;
            }
        } else lines = CatalogLines(preset->filters);
        maximus_autoeq::ImportReport report;
        MaximusParametricEq eq{};
        if (!maximus_autoeq::ImportEqualizerApo(lines, eq, &report) || !report.filters || report.ignored) {
            SetDlgItemTextW(dlg, IDC_HP_COUNT, Tr(L"No supported equalizer filters were found."));
        } else {
            picker->eq = eq;
            picker->notice = report.adjusted ?
                TrFormat(L"%ls: %d values limited to the supported range. Click Apply to use this preset.", preset->name.c_str(), report.adjusted) :
                TrFormat(L"%ls: preset loaded. Click Apply to use it.", preset->name.c_str());
            EndDialog(dlg, IDOK);
        }
    } else return FALSE;
    return TRUE;
}
}

// Shows the picker over `owner`. The search starts with a guess of the model from the current default output name.
// Returns true when `eq` and `notice` were filled; errors other than cancel are reported to the user.
bool ChooseHeadphonePreset(HWND owner, MaximusParametricEq& eq, std::wstring& notice) {
    Picker picker{{}, eq, notice};
    if (const auto* state = StateOf(owner)) picker.query = autoeq::ModelQuery(state->defaultOutput.name);
    picker.error = ReadPresets(picker.presets);
    if (!picker.error) {
        const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_HEADPHONES),
                                             GetAncestor(owner, GA_ROOT), PickerProc, reinterpret_cast<LPARAM>(&picker));
        if (result == IDOK) return true;
        if (result == -1) picker.error = GetLastError();
    }
    if (picker.error) Report(owner, Tr(L"Opening headphone presets"), picker.error);
    return false;
}
} // namespace maximus_studio::pages
