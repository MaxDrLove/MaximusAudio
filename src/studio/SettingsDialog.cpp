// Settings dialog of the studio: window transparency, player options, interface language, API keys of the online
// services, a report of the Windows decoders, and third-party notices. Everything runs on the UI thread except the
// decoder inspection, which is a short-lived worker thread that posts WM_APP_FORMATS when it is done.
// Besides the dialog, this file also owns the small HKCU preference values it edits (opacity, player options, tray
// hint) so that other pages read them through the functions at the end of the file.
#include "StudioPages.h"
#include "MediaFormats.h"
#include "MediaDownload.h"
#include "Network.h"
#include "OnlineServices.h"
#include "ProxyDialog.h"
#include "WebPlayer.h"

#include <shellapi.h>

#include <future>
#include <memory>
#include <thread>
#include <utility>

namespace maximus_studio::pages {
namespace {

// Key shared by the studio preferences. PlaybackOptions is one DWORD of flags: bit 0 sidecar subtitles, bit 1 keyless
// search, bits 8..15 the index of the default conversion format.
constexpr wchar_t kStudioKey[] = L"Software\\MaximusAudio\\Studio";
// Posted by the formats worker thread to the dialog when its report is ready.
constexpr UINT WM_APP_FORMATS = WM_APP + 30;
constexpr wchar_t kGroupGlyphs[] = L"\uE737\uE768\uE753\uE8A5"; // Window, Player, Online services, Formats
constexpr wchar_t kPlaybackValue[] = L"PlaybackOptions";
constexpr DWORD kSidecars = 1, kKeylessSearch = 2;
constexpr unsigned kFormatShift = 8;

// An edit box of the Online services group and the name of the secret it holds (read and written through
// online::ReadSecret and online::WriteSecret).
struct SecretField {
    int id;
    const wchar_t* name;
};
constexpr SecretField kSecrets[] = {
    {IDC_SET_YOUTUBE, online::kYouTubeKey},
    {IDC_SET_SC_ID, online::kSoundCloudId}, {IDC_SET_SC_SECRET, online::kSoundCloudSecret},
    {IDC_SET_TWITCH_ID, online::kTwitchId}, {IDC_SET_TWITCH_SECRET, online::kTwitchSecret}};

// State of one open dialog; it lives on the stack of ShowSettings and is reached through DWLP_USER. The initial*
// values let Cancel undo the live opacity preview and let Save write only what changed.
struct SettingsView {
    HWND owner = nullptr;
    int initialOpacity = 100;
    DWORD initialLanguage = CurrentLanguageChoice();
    bool languageSaved = false;
    DWORD language = 0; // the choice OK saved, when languageSaved
    PlaybackPreferences playback;
    std::future<formats::Report> pending;
    std::vector<std::wstring> secrets; // values read when the dialog opens (same order as kSecrets)
    std::unique_ptr<formats::Report> report;
    std::wstring reportText;
    bool notices = false;
    DialogLook look;
};

SettingsView* ViewOf(HWND dlg) { return reinterpret_cast<SettingsView*>(GetWindowLongPtrW(dlg, DWLP_USER)); }

// Control text with leading and trailing white space removed (keys pasted from a web page often carry some).
std::wstring Text(HWND dlg, int id) {
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(GetDlgItem(dlg, id))) + 1, L'\0');
    text.resize(static_cast<size_t>(GetDlgItemTextW(dlg, id, text.data(), static_cast<int>(text.size()))));
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return {};
    return text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1);
}

void OpenLink(HWND dlg, const std::wstring& link) {
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(dlg, L"open", link.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        ShowBox(dlg, Tr(L"Unable to open the link."), MB_OK | MB_ICONWARNING);
}

// Third-party notices (THIRD-PARTY-NOTICES.txt, embedded as UTF-8) with Windows line endings.
std::wstring Notices() {
    const HMODULE module = GetModuleHandleW(nullptr);
    const HRSRC found = FindResourceW(module, MAKEINTRESOURCEW(IDR_NOTICES), RT_RCDATA);
    const HGLOBAL loaded = found ? LoadResource(module, found) : nullptr;
    const auto* bytes = loaded ? static_cast<const char*>(LockResource(loaded)) : nullptr;
    if (!bytes) return {};
    const std::wstring text = net::Utf8ToWide(std::string_view(bytes, SizeofResource(module, found)));
    std::wstring out;
    out.reserve(text.size() + text.size() / 32);
    for (const wchar_t c : text) {
        if (c == L'\r') continue;
        if (c == L'\n') out += L'\r';
        out += c;
    }
    return out;
}

void ShowOpacity(HWND dlg, int percent) { SetDlgItemTextW(dlg, IDC_SET_OPACITY_VALUE, TrFormat(L"%d%%", percent).c_str()); }

// The same read-only box shows either the formats report or the notices; the button next to it switches between them,
// and the Store button needs a finished report to know which extensions are missing.
void ShowReport(HWND dlg, SettingsView& view) {
    SetDlgItemTextW(dlg, IDC_SET_REPORT, view.notices ? Notices().c_str() : view.reportText.c_str());
    SetDlgItemTextW(dlg, IDC_SET_NOTICES, view.notices ? Tr(L"Formats report") : Tr(L"Third-party notices"));
    EnableWindow(GetDlgItem(dlg, IDC_SET_STORE), view.report != nullptr);
}

// Shows whether the WebView2 runtime is installed, and offers the download link when it is not.
void ShowWebView(HWND dlg) {
    const std::wstring version = web::RuntimeVersion();
    SetDlgItemTextW(dlg, IDC_SET_WEBVIEW,
                    version.empty() ? Tr(L"WebView2 is missing: online services open in your browser.")
                                    : TrFormat(L"Microsoft Edge WebView2 %ls: online services play here.", version.c_str()).c_str());
    ShowWindow(GetDlgItem(dlg, IDC_SET_WEBVIEW_GET), version.empty() ? SW_SHOW : SW_HIDE);
}

// Writes one key only if it changed; `before` is then updated so that a later failure does not rewrite it.
bool SaveSecret(HWND dlg, const SecretField& field, std::wstring& before) {
    const std::wstring value = Text(dlg, field.id);
    if (value == before) return true;
    if (const LSTATUS status = online::WriteSecret(field.name, value)) {
        Report(dlg, Tr(L"Saving the keys"), status);
        return false;
    }
    before = value;
    return true;
}

// Menu of the official Microsoft extensions; a check mark means the decoder is already present.
void StoreMenu(HWND dlg, const SettingsView& view) {
    if (!view.report) return;
    const HMENU menu = CreatePopupMenu();
    if (!menu) return;
    std::vector<std::wstring> ids;
    for (const formats::Codec& codec : view.report->codecs) {
        if (codec.storeId.empty() || std::find(ids.begin(), ids.end(), codec.storeId) != ids.end()) continue;
        ids.push_back(codec.storeId);
        AppendMenuW(menu, MF_STRING | (codec.available ? MF_CHECKED : 0), ids.size(), codec.storeName.c_str());
    }
    RECT button{};
    GetWindowRect(GetDlgItem(dlg, IDC_SET_STORE), &button);
    const auto chosen = static_cast<size_t>(
        TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN, button.left, button.bottom, 0, dlg, nullptr));
    DestroyMenu(menu);
    if (chosen >= 1 && chosen <= ids.size()) OpenLink(dlg, formats::StoreUri(ids[chosen - 1]));
}

// The drop-down list is as wide as the longest language name, and scrolls when the catalogs outgrow its height.
void FillLanguages(HWND dlg, DWORD current) {
    const HWND combo = GetDlgItem(dlg, IDC_SET_LANGUAGE);
    HDC dc = GetDC(combo);
    const HGDIOBJ previous = dc ? SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(combo, WM_GETFONT, 0, 0))) : nullptr;
    int widest = 0;
    for (DWORD i = 0; i < LanguageChoiceCount(); ++i) {
        const wchar_t* label = LanguageLabel(i);
        AddItem(dlg, IDC_SET_LANGUAGE, label);
        SIZE size{};
        if (dc && GetTextExtentPoint32W(dc, label, static_cast<int>(wcslen(label)), &size)) widest = std::max<int>(widest, size.cx);
    }
    if (dc) {
        SelectObject(dc, previous);
        ReleaseDC(combo, dc);
    }
    const UINT dpi = GetDpiForWindow(dlg);
    SendMessageW(combo, CB_SETDROPPEDWIDTH, widest + GetSystemMetricsForDpi(SM_CXVSCROLL, dpi) + MulDiv(12, dpi, 96), 0);
    SendMessageW(combo, CB_SETCURSEL, current, 0);
}

// WM_INITDIALOG: translate, hide the options that do not apply to a Store package, load the stored values into the
// controls, then start the decoder inspection (slow) on a worker thread.
void Initialize(HWND dlg, SettingsView& view) {
    TranslateDialog(dlg);
    if (RunningPackaged()) {
        ShowWindow(GetDlgItem(dlg, IDC_SET_PROXIES), SW_HIDE);
        ShowWindow(GetDlgItem(dlg, IDC_SET_KEYLESS_SEARCH), SW_HIDE);
    }
    for (int i = 0; i < static_cast<int>(std::size(kGroupGlyphs)) - 1; ++i) {
        const wchar_t glyph[] = {kGroupGlyphs[i], L'\0'};
        SetDlgItemTextW(dlg, IDC_GLYPH + i, glyph);
    }
    view.look.Attach(dlg);
    FillLanguages(dlg, view.initialLanguage);
    const LSTATUS status = ReadPlaybackPreferences(view.playback);
    if (status != ERROR_SUCCESS) {
        Report(dlg, Tr(L"Playback preferences"), status);
        EndDialog(dlg, IDCANCEL);
        return;
    }
    CheckDlgButton(dlg, IDC_SET_SIDECARS, view.playback.sidecarSubtitles ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, IDC_SET_KEYLESS_SEARCH, view.playback.keylessSearch ? BST_CHECKED : BST_UNCHECKED);
    for (const auto& format : download::kFormats)
        SendDlgItemMessageW(dlg, IDC_SET_CONVERSION, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(format.pszName));
    SendDlgItemMessageW(dlg, IDC_SET_CONVERSION, CB_SETCURSEL, view.playback.conversionFormat, 0);
    SendDlgItemMessageW(dlg, IDC_SET_OPACITY, TBM_SETRANGEMIN, FALSE, kMinOpacity);
    SendDlgItemMessageW(dlg, IDC_SET_OPACITY, TBM_SETRANGEMAX, FALSE, 100);
    SendDlgItemMessageW(dlg, IDC_SET_OPACITY, TBM_SETPAGESIZE, 0, 10);
    SendDlgItemMessageW(dlg, IDC_SET_OPACITY, TBM_SETPOS, TRUE, view.initialOpacity);
    ShowOpacity(dlg, view.initialOpacity);
    for (const SecretField& field : kSecrets) {
        view.secrets.push_back(online::ReadSecret(field.name));
        SendDlgItemMessageW(dlg, field.id, EM_SETLIMITTEXT, 256, 0);
        SetDlgItemTextW(dlg, field.id, view.secrets.back().c_str());
    }
    ShowWebView(dlg);
    view.reportText = Tr(L"Checking the Windows decoders and displays…");
    ShowReport(dlg, view);
    // The worker only posts a message when done, so a dialog that closes first is harmless; the result is fetched
    // through the future on the UI thread (WM_APP_FORMATS).
    try {
        std::packaged_task<formats::Report()> inspect(formats::Inspect);
        view.pending = inspect.get_future();
        std::thread([dlg, inspect = std::move(inspect)]() mutable {
            inspect();
            PostMessageW(dlg, WM_APP_FORMATS, 0, 0);
        }).detach();
    } catch (const std::system_error&) {
        view.reportText = Tr(L"Could not read the formats report.");
        ShowReport(dlg, view);
    }
}

// OK handler: validates every choice first and then persists only what changed. Returns false (dialog stays open)
// on the first failure, after having reported it to the user.
bool Save(HWND dlg, SettingsView& view) {
    const int choice = Selected(dlg, IDC_SET_LANGUAGE);
    if (choice < 0 || static_cast<DWORD>(choice) >= LanguageChoiceCount()) {
        Report(dlg, Tr(L"Language"), ERROR_INVALID_DATA);
        return false;
    }
    const auto format = static_cast<DWORD>(Selected(dlg, IDC_SET_CONVERSION));
    if (format >= std::size(download::kFormats)) {
        Report(dlg, Tr(L"Default conversion format"), ERROR_INVALID_DATA);
        return false;
    }
    for (size_t i = 0; i < std::size(kSecrets); ++i)
        if (!SaveSecret(dlg, kSecrets[i], view.secrets[i])) return false;
    if (StudioState* state = StateOf(view.owner); state && state->opacity != view.initialOpacity) {
        if (const LSTATUS status = WriteOpacity(state->opacity)) {
            Report(dlg, Tr(L"Saving the transparency"), status);
            return false;
        }
        view.initialOpacity = state->opacity;
    }
    const PlaybackPreferences prefs{IsDlgButtonChecked(dlg, IDC_SET_SIDECARS) == BST_CHECKED,
                                    !RunningPackaged() && IsDlgButtonChecked(dlg, IDC_SET_KEYLESS_SEARCH) == BST_CHECKED, format};
    if (prefs != view.playback) {
        const DWORD flags = (prefs.sidecarSubtitles ? kSidecars : 0) | (prefs.keylessSearch ? kKeylessSearch : 0) |
                            (prefs.conversionFormat << kFormatShift);
        if (const LSTATUS status = RegSetKeyValueW(HKEY_CURRENT_USER, kStudioKey, kPlaybackValue, REG_DWORD, &flags, sizeof(flags))) {
            Report(dlg, Tr(L"Playback preferences"), status);
            return false;
        }
        view.playback = prefs;
    }
    if (const auto language = static_cast<DWORD>(choice); language != view.initialLanguage) {
        if (const LSTATUS status = SetLanguageChoice(language, false)) {
            Report(dlg, Tr(L"Language"), status);
            return false;
        }
        view.language = language;
        view.languageSaved = true;
        if (!OwnedByTray(view.owner)) Notice(view.owner, Tr(L"The language will change the next time you open the studio."));
    }
    return true;
}

// Live preview: the slider applies the opacity to the studio window at once; Cancel restores the initial value.
void SetOpacity(SettingsView& view, int percent) {
    if (StudioState* state = StateOf(view.owner)) {
        state->opacity = percent;
        RefreshOpacity(view.owner);
    }
}

// The view pointer arrives in WM_INITDIALOG and is stored in DWLP_USER, so every later message finds it there.
INT_PTR CALLBACK SettingsProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        auto* view = reinterpret_cast<SettingsView*>(lParam);
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        Initialize(dlg, *view);
        return TRUE;
    }
    auto* view = ViewOf(dlg);
    if (!view) return FALSE;
    if (view->look.Handle(dlg, message, wParam, lParam)) return TRUE;
    switch (message) {
    // Posted by the worker thread: collect the report only when the future is really ready.
    case WM_APP_FORMATS: {
        if (!view->pending.valid() || view->pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return TRUE;
        try {
            view->report = std::make_unique<formats::Report>(view->pending.get());
            view->reportText = formats::Describe(*view->report);
        } catch (const std::exception&) {
            view->reportText = Tr(L"Could not read the formats report.");
        }
        ShowReport(dlg, *view);
        return TRUE;
    }
    // Transparency trackbar: preview while dragging.
    case WM_HSCROLL:
        if (SliderOf(lParam) != IDC_SET_OPACITY) return FALSE;
        {
            const int percent = SliderPos(dlg, IDC_SET_OPACITY);
            ShowOpacity(dlg, percent);
            SetOpacity(*view, percent);
        }
        return TRUE;
    case WM_COMMAND:
        if (HIWORD(wParam) != BN_CLICKED) return FALSE;
        switch (LOWORD(wParam)) {
        case IDOK:
            if (Save(dlg, *view)) EndDialog(dlg, IDOK);
            return TRUE;
        case IDCANCEL:
            SetOpacity(*view, view->initialOpacity);
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        case IDC_SET_STORE: StoreMenu(dlg, *view); return TRUE;
        // The reveal checkbox toggles the password mask of the edit boxes that hold secrets (the other ids are
        // public identifiers and stay readable); the bullet is U+25CF.
        case IDC_SET_SHOW_KEYS: {
            const bool show = IsDlgButtonChecked(dlg, IDC_SET_SHOW_KEYS) == BST_CHECKED;
            for (const int id : {IDC_SET_YOUTUBE, IDC_SET_SC_SECRET, IDC_SET_TWITCH_SECRET}) {
                SendDlgItemMessageW(dlg, id, EM_SETPASSWORDCHAR, show ? 0 : L'\x25cf', 0);
                InvalidateRect(GetDlgItem(dlg, id), nullptr, TRUE);
            }
            return TRUE;
        }
        case IDC_SET_NOTICES:
            view->notices = !view->notices;
            ShowReport(dlg, *view);
            return TRUE;
        case IDC_SET_WEBVIEW_GET: OpenLink(dlg, web::kRuntimeDownload); return TRUE;
        case IDC_SET_PROXIES:
            if (!RunningPackaged()) ShowProxies(dlg);
            return TRUE;
        default: return FALSE;
        }
    default:
        return FALSE;
    }
}

} // namespace

// Without a stored value: sidecar subtitles off, conversion format 0, and keyless search on except in a Store
// package (where the option is hidden and always off).
PlaybackPreferences DefaultPlaybackPreferences(bool packaged) {
    PlaybackPreferences prefs;
    prefs.keylessSearch = !packaged;
    return prefs;
}

// A missing value is not an error: the defaults apply. Any other registry failure is returned to the caller.
LSTATUS ReadPlaybackPreferences(PlaybackPreferences& prefs) {
    DWORD flags = 0, size = sizeof(flags);
    const LSTATUS status = RegGetValueW(HKEY_CURRENT_USER, kStudioKey, kPlaybackValue, RRF_RT_REG_DWORD, nullptr, &flags, &size);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) {
        prefs = DefaultPlaybackPreferences(RunningPackaged());
        return ERROR_SUCCESS;
    }
    if (status != ERROR_SUCCESS) return status;
    prefs = {(flags & kSidecars) != 0, !RunningPackaged() && (flags & kKeylessSearch) != 0, (flags >> kFormatShift) & 0xff};
    return ERROR_SUCCESS;
}

// Window opacity in percent (kMinOpacity..100); anything unreadable or out of range falls back to opaque or is clamped.
int ReadOpacity() {
    DWORD value = 100, size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kStudioKey, L"Opacity", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
        value = 100;
    return std::clamp(static_cast<int>(std::min<DWORD>(value, 100)), kMinOpacity, 100);
}

LSTATUS WriteOpacity(int percent) {
    const DWORD value = static_cast<DWORD>(std::clamp(percent, kMinOpacity, 100));
    return RegSetKeyValueW(HKEY_CURRENT_USER, kStudioKey, L"Opacity", REG_DWORD, &value, sizeof(value));
}

// Applies the opacity with a layered window. At 100 percent the layered style is removed again so the window is
// drawn normally and unchanged.
void ApplyOpacity(HWND window, int percent) {
    percent = std::clamp(percent, kMinOpacity, 100);
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if (percent == 100) {
        if (!(style & WS_EX_LAYERED)) return;
        SetWindowLongPtrW(window, GWL_EXSTYLE, style & ~WS_EX_LAYERED);
        RedrawWindow(window, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
        return;
    }
    if (!(style & WS_EX_LAYERED)) SetWindowLongPtrW(window, GWL_EXSTYLE, style | WS_EX_LAYERED);
    SetLayeredWindowAttributes(window, 0, static_cast<BYTE>(MulDiv(percent, 255, 100)), LWA_ALPHA);
}

// Re-applies the stored opacity to the top-level window, honouring a temporary opaque hold (see HoldOpaque).
void RefreshOpacity(HWND window) {
    const HWND root = GetAncestor(window, GA_ROOT);
    if (const StudioState* state = StateOf(root)) ApplyOpacity(root, state->opaqueHold ? 100 : state->opacity);
}

// A page that embeds a video asks for full opacity while it is shown; the stored opacity applies again once the hold
// ends. The user is told about it when transparency is in use.
void HoldOpaque(HWND page, bool hold) {
    StudioState* state = StateOf(page);
    if (!state || state->opaqueHold == hold) return;
    state->opaqueHold = hold;
    RefreshOpacity(page);
    if (hold && state->opacity < 100)
        Notice(page, Tr(L"The window stays opaque while a video is shown here; detach the video to keep it transparent."));
}

// True exactly once: the first call records that the tray hint was shown and returns true; later calls return false.
bool TakeTrayHint() {
    DWORD told = 0, size = sizeof(told);
    if (RegGetValueW(HKEY_CURRENT_USER, kStudioKey, L"TrayHint", RRF_RT_REG_DWORD, nullptr, &told, &size) == ERROR_SUCCESS && told)
        return false;
    told = 1;
    return RegSetKeyValueW(HKEY_CURRENT_USER, kStudioKey, L"TrayHint", REG_DWORD, &told, sizeof(told)) == ERROR_SUCCESS;
}

// Modal dialog. When the language changed and the studio is owned by the tray window, that window is told so it can
// apply the new language itself; otherwise the user is asked to reopen the studio (see Save).
INT_PTR ShowSettings(HWND owner) {
    SettingsView view;
    view.owner = GetAncestor(owner, GA_ROOT);
    if (const StudioState* state = StateOf(view.owner)) view.initialOpacity = state->opacity;
    else view.initialOpacity = ReadOpacity();
    const INT_PTR result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_SETTINGS), view.owner, SettingsProc,
                                           reinterpret_cast<LPARAM>(&view));
    if (view.languageSaved && OwnedByTray(view.owner))
        PostMessageW(GetWindow(view.owner, GW_OWNER), WM_APP_LANGUAGE, view.language, 0);
    return result;
}

} // namespace maximus_studio::pages
