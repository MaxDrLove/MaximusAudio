// The Karaoke page of the studio: a dialog page where the user sees the lyrics of the current song, searches them by
// hand, fixes the timing offset and chooses the look of the lyrics shown in the visualizer. The page owns no state of
// its own: everything lives in the karaoke module (Karaoke.cpp), which runs its worker threads and network access.
// This file only mirrors a snapshot of that state into the controls, on the UI thread, from a 200 ms timer and from
// refresh messages.
#include "StudioPages.h"
#include "StudioLayout.h"
#include "Karaoke.h"

#include <cmath>
#include <memory>

namespace maximus_studio::pages {
namespace {

constexpr UINT_PTR kKaraokeTimer = 1;
constexpr UINT kKaraokeTickMs = 200;
// Slider steps are 100 ms, so the position of the slider times this value is the offset in milliseconds.
constexpr int kOffsetStep = 100; // ms per slider step

// Page state kept in the dialog user data (DWLP_USER). The fields remember what is already on screen, so the periodic
// update only touches a control when its value really changed (avoids flicker and keeps the list selection).
struct KaraokeView {
    karaoke::Snapshot snapshot;
    unsigned shown = 0;     // revision shown in the list
    std::wstring mediaKey;  // last detected track copied into the fields
    int line = -2;          // line selected by the program
    int offset = INT_MIN;   // offset shown
};

KaraokeView* ViewOf(HWND dlg) { return reinterpret_cast<KaraokeView*>(GetWindowLongPtrW(dlg, DWLP_USER)); }

// Reads a dialog text field fully: the buffer is sized from the length reported by the control, plus the terminator.
std::wstring Text(HWND dlg, int id) {
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(GetDlgItem(dlg, id))) + 1, L'\0');
    text.resize(static_cast<size_t>(GetDlgItemTextW(dlg, id, text.data(), static_cast<int>(text.size()))));
    return text;
}

// Sets a field only when the text differs: rewriting an identical text would reset the caret and selection of an edit
// control and make static text flicker on every timer tick.
void SetText(HWND dlg, int id, const std::wstring& text) {
    if (Text(dlg, id) != text) SetDlgItemTextW(dlg, id, text.c_str());
}

// Minutes and seconds (m:ss) of a position in milliseconds; negative values show as zero.
std::wstring Clock(int ms) {
    const int seconds = std::max(0, ms) / 1000;
    wchar_t text[24]{};
    swprintf_s(text, L"%d:%02d", seconds / 60, seconds % 60);
    return text;
}

// Artist and title separated by an en dash, or the title alone when the artist is unknown.
std::wstring SongText(const lyrics::Song& song) {
    return song.artist.empty() ? song.title : song.artist + L" \u2013 " + song.title;
}

// The status line: what the lyrics search is doing, preceded by the song it concerns when known. A retry countdown
// is shown while the lyrics service asks to slow down.
std::wstring StatusText(const karaoke::Snapshot& s) {
    using karaoke::Status;
    std::wstring text;
    switch (s.status) {
    case Status::Searching: text = Tr(L"Searching lyrics on lrclib.net…"); break;
    case Status::Synced: text = Tr(L"Synced lyrics found."); break;
    case Status::Plain: text = Tr(L"Lyrics found (not synced)."); break;
    case Status::Instrumental: text = Tr(L"Instrumental track."); break;
    case Status::NotFound: text = Tr(L"No lyrics found for this song."); break;
    case Status::Busy: text = TrFormat(L"Lyrics service busy: retry in %d s.", std::max(1, s.retrySeconds)); break;
    case Status::Failed: text = TrFormat(L"Lyrics service unavailable (0x%08lX).", static_cast<unsigned long>(s.error)); break;
    default: return Tr(L"Enter a title, or play a song with auto-search on.");
    }
    return s.song.title.empty() ? text : SongText(s.song) + L"\n" + text;
}

// Describes where the song and the clock come from: the studio own player, the Windows media session of another
// program, or nothing; plus whether the lyrics follow a real playback position or only a stopwatch started by hand.
std::wstring NowText(const karaoke::Snapshot& s) {
    using karaoke::Timing;
    std::wstring text = s.mediaSource == Timing::Player ? TrFormat(L"Media player: %ls", SongText(s.media).c_str()) :
                        s.mediaSource == Timing::System ? TrFormat(L"System media: %ls", SongText(s.media).c_str()) :
                                                          std::wstring(Tr(L"No song detected."));
    const std::wstring at = Clock(s.positionMs);
    if (s.timing == Timing::Stopwatch) text += L"\n" + TrFormat(L"Stopwatch: %ls", at.c_str());
    else if (s.timing != Timing::None)
        text += L"\n" + (s.playing ? TrFormat(L"Lyrics follow the playback: %ls", at.c_str()) : TrFormat(L"Playback paused: %ls", at.c_str()));
    return text;
}

// Shows the offset in seconds with one decimal, using the decimal separator of the user locale and a real minus sign
// (U+2212) for negative values. Rounded to tenths because the slider moves in steps of 100 ms.
void ShowOffset(HWND dlg, int ms) {
    const int tenths = static_cast<int>(std::lround(ms / 100.0));
    const wchar_t* sign = tenths > 0 ? L"+" : tenths < 0 ? L"\u2212" : L"";
    const wchar_t point = DecimalPoint();
    wchar_t text[24]{};
    swprintf_s(text, L"%ls%d%lc%d s", sign, std::abs(tenths) / 10, point, std::abs(tenths) % 10);
    SetText(dlg, IDC_KARAOKE_OFFSET_VALUE, text);
}

// Refills the list box with the lyrics. Redraw is turned off and storage is reserved first so a long song is added
// without repainting per line. An empty line of synced lyrics (an instrumental break) is shown as a music note.
void FillLyrics(HWND dlg, const karaoke::Snapshot& s) {
    const HWND list = GetDlgItem(dlg, IDC_KARAOKE_LYRICS);
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    SendMessageW(list, LB_INITSTORAGE, s.lyrics.lines.size(), 0);
    for (const auto& line : s.lyrics.lines) {
        const wchar_t* text = line.text.empty() && s.lyrics.synced ? L"\u266A" : line.text.c_str();
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
    }
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, nullptr, TRUE);
}

// Selects the current line and scrolls so it stays in the middle of the visible rows. A negative line clears the
// selection (before the first line or without synced lyrics).
void FollowLine(HWND dlg, int line) {
    const HWND list = GetDlgItem(dlg, IDC_KARAOKE_LYRICS);
    SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(line), 0);
    if (line < 0) return;
    RECT client{};
    GetClientRect(list, &client);
    const int item = std::max(1, static_cast<int>(SendMessageW(list, LB_GETITEMHEIGHT, 0, 0)));
    const int visible = std::max(1, static_cast<int>(client.bottom / item));
    SendMessageW(list, LB_SETTOPINDEX, static_cast<WPARAM>(std::max(0, line - visible / 2)), 0);
}

// True while the user types in the artist or title field: automatic updates must then not overwrite the text.
bool Editing(HWND dlg) {
    const HWND focus = GetFocus();
    return focus && (focus == GetDlgItem(dlg, IDC_KARAOKE_ARTIST) || focus == GetDlgItem(dlg, IDC_KARAOKE_TITLE));
}

// One refresh of the whole page from a new snapshot. The list is rebuilt only when the revision number changes (new
// lyrics); the artist and title fields follow the detected track only when it changed and the user is not typing.
// view.line is set to -2, which never matches a real line, to force the selection to be redone after a rebuild.
void Update(HWND dlg, KaraokeView& view) {
    auto& s = view.snapshot;
    karaoke::Read(s);
    if (s.revision != view.shown) {
        view.shown = s.revision;
        FillLyrics(dlg, s);
        view.line = -2;
        EnableWindow(GetDlgItem(dlg, IDC_KARAOKE_RESTART), s.lyrics.synced);
        const std::wstring key = s.mediaSource == karaoke::Timing::None ? std::wstring() : lyrics::KeyOf(s.media);
        if (key != view.mediaKey && !key.empty() && !Editing(dlg)) {
            SetText(dlg, IDC_KARAOKE_ARTIST, s.media.artist);
            SetText(dlg, IDC_KARAOKE_TITLE, s.media.title);
        }
        view.mediaKey = key;
    }
    const int line = s.lyrics.synced ? s.line : -1;
    if (line != view.line) {
        view.line = line;
        FollowLine(dlg, line);
    }
    if (s.offsetMs != view.offset) {
        view.offset = s.offsetMs;
        SendDlgItemMessageW(dlg, IDC_KARAOKE_OFFSET, TBM_SETPOS, TRUE, s.offsetMs / kOffsetStep);
        ShowOffset(dlg, s.offsetMs);
    }
    SetText(dlg, IDC_KARAOKE_STATUS, StatusText(s));
    SetText(dlg, IDC_KARAOKE_NOW, NowText(s));
    CheckDlgButton(dlg, IDC_VIS_OVERLAY, VisualizerOverlayVisible() ? BST_CHECKED : BST_UNCHECKED);
}

// Manual search from the typed fields; only the title is mandatory (artist may be empty).
void SearchLyrics(HWND dlg) {
    const std::wstring artist = Text(dlg, IDC_KARAOKE_ARTIST), title = Text(dlg, IDC_KARAOKE_TITLE);
    if (title.find_first_not_of(L" \t") == std::wstring::npos) {
        Notice(dlg, Tr(L"Enter the song title."));
        SetFocus(GetDlgItem(dlg, IDC_KARAOKE_TITLE));
        return;
    }
    karaoke::Search(artist, title);
    if (auto* view = ViewOf(dlg)) Update(dlg, *view);
}
} // namespace

// Dialog procedure of the page (hosted by the main studio window). Flow: WM_INITDIALOG fills the controls and starts
// the karaoke module, a timer keeps the page in sync while it is visible, WM_COMMAND and WM_HSCROLL forward the user
// choices to the module, which stores them.
INT_PTR CALLBACK KaraokeProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_INITDIALOG: {
        auto view = std::make_unique<KaraokeView>();
        SetupSlider(dlg, IDC_KARAOKE_OFFSET, -karaoke::kMaxOffsetMs / kOffsetStep, karaoke::kMaxOffsetMs / kOffsetStep, 5);
        SendDlgItemMessageW(dlg, IDC_KARAOKE_ARTIST, EM_SETLIMITTEXT, 200, 0);
        SendDlgItemMessageW(dlg, IDC_KARAOKE_TITLE, EM_SETLIMITTEXT, 200, 0);
        CheckDlgButton(dlg, IDC_KARAOKE_AUTO, karaoke::AutoSearch() ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_KARAOKE_SHOW, karaoke::InVisualizer() ? BST_CHECKED : BST_UNCHECKED);
        for (int i = 0; i < lyricslook::kThemeCount; ++i)
            AddItem(dlg, IDC_KARAOKE_THEME, Tr(lyricslook::LookOf(static_cast<lyricslook::Theme>(i)).name));
        for (int i = 0; i < lyricslook::kMotionCount; ++i)
            AddItem(dlg, IDC_KARAOKE_MOTION, Tr(lyricslook::MotionName(static_cast<lyricslook::Motion>(i))));
        SendDlgItemMessageW(dlg, IDC_KARAOKE_THEME, CB_SETCURSEL, static_cast<WPARAM>(karaoke::LyricsTheme()), 0);
        SendDlgItemMessageW(dlg, IDC_KARAOKE_MOTION, CB_SETCURSEL, static_cast<WPARAM>(karaoke::LyricsMotion()), 0);
        CheckDlgButton(dlg, IDC_KARAOKE_HIGHLIGHT, karaoke::LyricsHighlight() ? BST_CHECKED : BST_UNCHECKED);
        SetVisualizerLyricsPreview(GetDlgItem(dlg, IDC_VIS_PANEL), true);
        karaoke::Start(); // network use is limited to the lyrics and radio titles of auto-search, and to the Search button
        Update(dlg, *view);
        if (!view->snapshot.song.title.empty() && view->mediaKey.empty()) { // lyrics from a previous search
            SetText(dlg, IDC_KARAOKE_ARTIST, view->snapshot.song.artist);
            SetText(dlg, IDC_KARAOKE_TITLE, view->snapshot.song.title);
        }
        SetWindowLongPtrW(dlg, DWLP_USER, reinterpret_cast<LONG_PTR>(view.release()));
        SetTimer(dlg, kKaraokeTimer, kKaraokeTickMs, nullptr);
        layout::Install(dlg, IDD_KARAOKE);
        return TRUE;
    }
    case WM_DESTROY:
        KillTimer(dlg, kKaraokeTimer);
        delete ViewOf(dlg);
        SetWindowLongPtrW(dlg, DWLP_USER, 0);
        return FALSE;
    // The page behind a hidden tab skips the update to save work; it is refreshed when the tab is shown.
    case WM_TIMER:
        if (wParam != kKaraokeTimer) return FALSE;
        if (auto* view = ViewOf(dlg); view && IsWindowVisible(dlg)) Update(dlg, *view);
        return TRUE;
    case WM_APP_REFRESH:
        if (auto* view = ViewOf(dlg)) Update(dlg, *view);
        return TRUE;
    case WM_APP_PAGE_ENTER: // Enter in the artist or title field: search
        if (!Editing(dlg)) return FALSE;
        SearchLyrics(dlg);
        SetWindowLongPtrW(dlg, DWLP_MSGRESULT, 1);
        return TRUE;
    // Offset slider: the module keeps the value (in ms, within plus or minus kMaxOffsetMs); the hint is shown only when
    // the user releases the slider, not on every step of a drag.
    case WM_HSCROLL:
        if (SliderOf(lParam) != IDC_KARAOKE_OFFSET) return FALSE;
        karaoke::SetOffset(SliderPos(dlg, IDC_KARAOKE_OFFSET) * kOffsetStep);
        if (LOWORD(wParam) == TB_ENDTRACK) Notice(dlg, Tr(L"Positive: lyrics earlier; negative: lyrics later."));
        if (auto* view = ViewOf(dlg)) Update(dlg, *view);
        return TRUE;
    case WM_COMMAND:
        break;
    default:
        return FALSE;
    }
    const int id = LOWORD(wParam);
    const int code = HIWORD(wParam);
    if (id == IDOK) {
        if (Editing(dlg)) SearchLyrics(dlg);
        else SendMessageW(GetParent(dlg), WM_COMMAND, IDOK, 0);
        return TRUE;
    }
    // Double click on a line of synced lyrics: align the lyrics clock so that this line is the current one.
    if (id == IDC_KARAOKE_LYRICS && code == LBN_DBLCLK) {
        const int line = static_cast<int>(SendDlgItemMessageW(dlg, IDC_KARAOKE_LYRICS, LB_GETCURSEL, 0, 0));
        if (line < 0 || !ViewOf(dlg) || !ViewOf(dlg)->snapshot.lyrics.synced) return TRUE;
        karaoke::SeekToLine(line);
        Notice(dlg, Tr(L"Lyrics synchronized on this line."));
        return TRUE;
    }
    if (code == CBN_SELCHANGE && (id == IDC_KARAOKE_THEME || id == IDC_KARAOKE_MOTION)) {
        const int index = Selected(dlg, id);
        if (index < 0) return TRUE;
        if (id == IDC_KARAOKE_THEME) {
            const auto theme = static_cast<lyricslook::Theme>(index);
            karaoke::SetLyricsTheme(theme);
            Notice(dlg, TrFormat(L"Lyrics theme “%ls” saved.", Tr(lyricslook::LookOf(theme).name)));
        } else {
            const auto motion = static_cast<lyricslook::Motion>(index);
            karaoke::SetLyricsMotion(motion);
            Notice(dlg, TrFormat(L"Lyrics animation “%ls” saved.", Tr(lyricslook::MotionName(motion))));
        }
        return TRUE;
    }
    if (code != BN_CLICKED) return FALSE;
    switch (id) {
    case IDC_KARAOKE_SEARCH:
        SearchLyrics(dlg);
        break;
    case IDC_KARAOKE_RESTART:
        karaoke::Restart();
        Notice(dlg, Tr(L"Lyrics restarted from the beginning."));
        break;
    case IDC_KARAOKE_AUTO: {
        const bool enabled = IsDlgButtonChecked(dlg, IDC_KARAOKE_AUTO) == BST_CHECKED;
        karaoke::SetAutoSearch(enabled);
        Notice(dlg, enabled ? Tr(L"Auto-search on: the lyrics of the playing song are looked up on lrclib.net.")
                            : Tr(L"Auto-search off: lyrics are looked up only on request."));
        break;
    }
    case IDC_KARAOKE_SHOW: {
        const bool enabled = IsDlgButtonChecked(dlg, IDC_KARAOKE_SHOW) == BST_CHECKED;
        karaoke::SetInVisualizer(enabled);
        Notice(dlg, enabled ? Tr(L"Lyrics appear in the visualizer.") : Tr(L"Lyrics hidden in the visualizer."));
        break;
    }
    case IDC_KARAOKE_HIGHLIGHT: {
        const bool enabled = IsDlgButtonChecked(dlg, IDC_KARAOKE_HIGHLIGHT) == BST_CHECKED;
        karaoke::SetLyricsHighlight(enabled);
        Notice(dlg, enabled ? Tr(L"The sung part of the line is highlighted.") : Tr(L"The whole line keeps a single color."));
        break;
    }
    case IDC_VIS_FULL:
    case IDC_VIS_OVERLAY:
        ShowVisualizerWindow(dlg, id);
        break;
    default:
        return FALSE;
    }
    if (auto* view = ViewOf(dlg)) Update(dlg, *view);
    return TRUE;
}
} // namespace maximus_studio::pages
