// Layout gallery of the studio test (declared in StudioGallery.h). It opens the real studio window and its Settings
// window in this process, shows every page at six window sizes (min, wide, tall, large, max, min-again) and fails on any
// geometry defect: a control outside its parent, collapsed or overlapping controls, clipped text, a page that does not
// follow the window, or a control that does not return to its place after a resize round trip. Pure style deviations
// (off-grid groups, list boxes without NOINTEGRALHEIGHT, a blank screenshot) are only warnings and do not fail the run.
// Run: StudioTest with the --gallery switch followed by an output directory, then optionally --shots and a language
// list (comma-separated catalog tags, or all), for example in CTest as maximus_studio_gallery (timeout 120 s). The
// gallery.log file and, with --shots, one PNG per page and size are written to that directory (build folder: gallery).
// Isolation: RunIsolated gives the studio private HKLM and HKCU roots, the HTTP transport is replaced by one that always
// fails and network discovery by an empty list, so no request leaves the process.
#include <winsock2.h>
#include "StudioGallery.h"
#include "IptvLists.h"
#include "IsolatedRun.h"
#include "Karaoke.h"
#include "Network.h"
#include "NetworkMedia.h"
#include "StudioCore.h"
#include "StudioLayout.h"
#include "resource.h"
#include <commctrl.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {
using namespace maximus_studio;
using Microsoft::WRL::ComPtr;

// One page of the studio: dialog template id, the short name used in logs and file names, and the id of the view
// button to click first when several pages share a template (Equalizer manual or Auto EQ).
struct PageEntry {
    int id;
    const wchar_t* name;
    int view = 0;
};
constexpr PageEntry kPages[] = {
    {IDD_SOUND, L"sound", IDC_EQ_MANUAL_VIEW}, {IDD_SPATIAL, L"spatial"}, {IDD_EFFECTS, L"effects"}, {IDD_DEVICES, L"devices"},
    {IDD_MIXER, L"mixer"},   {IDD_VISUALIZER, L"visualizer"}, {IDD_PLAYER, L"player"},   {IDD_KARAOKE, L"karaoke"},
    {IDD_SOUND, L"autoeq", IDC_EQ_AUTO_VIEW},
};

// Window sizes as a percentage of the minimum; 0 = maximized.
// The sequence ends with min-again so that a return to the minimum is compared with the first visit (no drift).
struct Step {
    const wchar_t* name;
    int widthPercent, heightPercent;
};
constexpr Step kSteps[] = {{L"min", 100, 100}, {L"wide", 150, 100}, {L"tall", 100, 140},
                           {L"large", 150, 140}, {L"max", 0, 0},     {L"min-again", 100, 100}};

// State of the current run: counters for the final summary, the current location text (language, page, size) put in
// front of every message, and the sizes recorded per step to compare pages with each other.
struct Gallery {
    std::filesystem::path root, directory;
    bool shots = false;
    std::ofstream log;
    std::wstring language, where;
    int failures = 0, warnings = 0, checks = 0, images = 0, visited = 0;
    HWND studio = nullptr;
    bool explored = false;
    std::map<std::wstring, RECT> frames;
};
Gallery g;

std::string Utf8(const std::wstring& text) {
    if (text.empty()) return {};
    std::string out(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr);
    return out;
}

std::wstring Fmt(const wchar_t* format, ...) {
    wchar_t buffer[1024];
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, _TRUNCATE, format, args);
    va_end(args);
    return buffer;
}

// Message sink: every line goes to the console and, when open, to gallery.log. FAIL lines make the run fail, warn lines
// are informative.
void Emit(const wchar_t* level, const std::wstring& text) {
    const std::string line = Utf8(std::wstring(level) + L" " + g.where + L": " + text) + "\n";
    std::fwrite(line.data(), 1, line.size(), stdout);
    if (g.log) g.log << line;
}
void Fail(const std::wstring& text) {
    ++g.failures;
    Emit(L"FAIL", text);
}
void Warn(const std::wstring& text) {
    ++g.warnings;
    Emit(L"warn", text);
}

std::wstring ClassOf(HWND window) {
    wchar_t name[64]{};
    GetClassNameW(window, name, ARRAYSIZE(name));
    return name;
}

std::wstring TextOf(HWND window) {
    const int length = GetWindowTextLengthW(window);
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    text.resize(static_cast<size_t>(GetWindowTextW(window, text.data(), length + 1)));
    return text;
}

std::wstring Describe(HWND window) {
    std::wstring text = TextOf(window);
    if (text.size() > 30) text = text.substr(0, 30) + L"...";
    return Fmt(L"#%d %ls \"%ls\"", GetDlgCtrlID(window), ClassOf(window).c_str(), text.c_str());
}

// Rectangle of child in the client coordinates of parent.
RECT RectIn(HWND child, HWND parent) {
    RECT rect{};
    GetWindowRect(child, &rect);
    MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&rect), 2);
    return rect;
}

std::wstring Text(const RECT& r) { return Fmt(L"(%ld,%ld)-(%ld,%ld)", r.left, r.top, r.right, r.bottom); }

// Glyph controls are icon-like overlays placed on top of other controls on purpose: they are excluded from the overlap
// and text checks.
bool IsGlyph(int id) { return id >= IDC_GLYPH && id <= IDC_GLYPH_LAST; }

bool IsGroupBox(HWND window) {
    return ClassOf(window) == L"Button" && (GetWindowLongPtrW(window, GWL_STYLE) & BS_TYPEMASK) == BS_GROUPBOX;
}

// A window that holds other controls to check: a dialog page or one of the studio own custom panels.
bool IsContainer(HWND window) {
    const std::wstring type = ClassOf(window);
    return type == L"#32770" || type.rfind(L"MaximusAudio.", 0) == 0;
}

// Finds a control by id at any depth (GetDlgItem alone only sees direct children).
HWND FindById(HWND root, int id) {
    if (HWND direct = GetDlgItem(root, id)) return direct;
    struct Query {
        int id;
        HWND found;
    } query{id, nullptr};
    EnumChildWindows(root, [](HWND window, LPARAM data) -> BOOL {
        auto* q = reinterpret_cast<Query*>(data);
        if (GetDlgCtrlID(window) != q->id) return TRUE;
        q->found = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&query));
    return query.found;
}

// Runs the message loop of this thread for the given time so that resizes, deferred layouts and timers complete
// before the geometry is read.
void Pump(DWORD milliseconds) {
    const DWORD end = GetTickCount() + milliseconds;
    do {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        Sleep(10);
    } while (static_cast<int>(end - GetTickCount()) > 0);
}

// Size in pixels the text needs with the font of the control (word wrapped to wrapWidth when it is positive).
SIZE MeasureText(HWND window, const std::wstring& text, int wrapWidth, bool prefix) {
    HDC dc = GetDC(window);
    if (!dc) return {};
    const auto font = reinterpret_cast<HFONT>(SendMessageW(window, WM_GETFONT, 0, 0));
    HGDIOBJ old = SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));
    RECT box{0, 0, wrapWidth > 0 ? wrapWidth : 0x7FFF, 0};
    const UINT flags = DT_CALCRECT | DT_LEFT | (prefix ? 0 : DT_NOPREFIX) | (wrapWidth > 0 ? DT_WORDBREAK : DT_SINGLELINE);
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &box, flags);
    SelectObject(dc, old);
    ReleaseDC(window, dc);
    return {box.right - box.left, box.bottom - box.top};
}

// Empty when the text of the control is fully visible in its client area.
// The margins subtracted below (16 px group box, 20 px check box and radio glyph, 8 px button, scroll arrow plus 6 px
// combo box, all scaled by DPI) are the room that the standard controls take for their own frame; a drop-down item
// needs 4 px of slack in the list.
std::wstring TextProblem(HWND window, const std::wstring& type) {
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    RECT client{};
    GetClientRect(window, &client);
    const UINT dpi = GetDpiForWindow(window) ? GetDpiForWindow(window) : 96;
    const auto px = [dpi](int value) { return MulDiv(value, static_cast<int>(dpi), 96); };
    const std::wstring text = TextOf(window);
    if (text.empty() || IsGlyph(GetDlgCtrlID(window))) return {};
    const auto verdict = [&](const SIZE& need, int width, int height) -> std::wstring {
        if (need.cx <= width && need.cy <= height) return {};
        return Fmt(L"text clipped: needs %dx%d px, has %dx%d", need.cx, need.cy, width, height);
    };
    if (type == L"Static") {
        const int kind = static_cast<int>(style & SS_TYPEMASK);
        const bool wraps = kind == SS_LEFT || kind == SS_CENTER || kind == SS_RIGHT;
        if (!wraps && kind != SS_SIMPLE && kind != SS_LEFTNOWORDWRAP) return {};
        const bool single = !wraps || (style & SS_ELLIPSISMASK) != 0;
        return verdict(MeasureText(window, text, single ? 0 : client.right, (style & SS_NOPREFIX) == 0), client.right, client.bottom);
    }
    if (type == L"Button") {
        if (style & (BS_ICON | BS_BITMAP)) return {};
        const bool multiline = (style & BS_MULTILINE) != 0;
        switch (style & BS_TYPEMASK) {
        case BS_GROUPBOX:
            return verdict(MeasureText(window, text, 0, true), client.right - px(16), client.bottom);
        case BS_CHECKBOX:
        case BS_AUTOCHECKBOX:
        case BS_3STATE:
        case BS_AUTO3STATE:
        case BS_RADIOBUTTON:
        case BS_AUTORADIOBUTTON: {
            const int room = client.right - px(20);
            return verdict(MeasureText(window, text, multiline ? room : 0, true), room, client.bottom);
        }
        default: {
            // The glyph of a command button, and its margin, come out of the room of the label.
            BUTTON_IMAGELIST image{};
            int glyph = 0;
            if (Button_GetImageList(window, &image) && image.himl && image.himl != BCCL_NOGLYPH) {
                int width = 0, height = 0;
                if (ImageList_GetIconSize(image.himl, &width, &height)) glyph = width + image.margin.left + image.margin.right;
            }
            const int room = client.right - px(8) - glyph;
            return verdict(MeasureText(window, text, multiline ? room : 0, true), room, client.bottom);
        }
        }
    }
    if (type == L"ComboBox") {
        const int arrow = GetSystemMetricsForDpi(SM_CXVSCROLL, dpi);
        if (const std::wstring shown = verdict(MeasureText(window, text, 0, false), client.right - arrow - px(6), client.bottom);
            !shown.empty())
            return L"selected item " + shown;
        const LRESULT count = SendMessageW(window, CB_GETCOUNT, 0, 0);
        const LRESULT dropped = SendMessageW(window, CB_GETDROPPEDWIDTH, 0, 0);
        for (LRESULT i = 0; dropped > 0 && i < count && i < 200; ++i) {
            const LRESULT length = SendMessageW(window, CB_GETLBTEXTLEN, static_cast<WPARAM>(i), 0);
            if (length <= 0) continue;
            std::wstring item(static_cast<size_t>(length) + 1, L'\0');
            SendMessageW(window, CB_GETLBTEXT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(item.data()));
            item.resize(static_cast<size_t>(length));
            const int need = MeasureText(window, item, 0, false).cx;
            if (need + px(4) > dropped) return Fmt(L"list item \"%ls\" is wider than the drop-down (%d > %d px)", item.c_str(), need, static_cast<int>(dropped));
        }
    }
    return {};
}

// A localized tab label can be longer than the strip: the tabs must stay on one row and inside the control.
void CheckTabs(HWND tabs) {
    RECT strip{}, tab{};
    GetClientRect(tabs, &strip);
    if (TabCtrl_GetRowCount(tabs) != 1) Fail(L"the tab strip wraps onto several rows");
    for (int i = 0, n = TabCtrl_GetItemCount(tabs); i < n; ++i)
        if (!TabCtrl_GetItemRect(tabs, i, &tab) || tab.left < strip.left || tab.right > strip.right || tab.bottom > strip.bottom)
            Fail(Fmt(L"tab %d lies outside the strip %ls", i, Text(tab).c_str()));
}

// Geometry checks of the visible children of parent: collapsed, outside the parent client area, clipped text, list box
// style, tabs, then every pair for overlap. An overlap of 1 px or less is ignored, a group box may surround the controls
// it contains, and glyphs are exempt. With recurse the checks go down into nested containers.
void CheckContainer(HWND parent, bool recurse) {
    RECT client{};
    GetClientRect(parent, &client);
    std::vector<HWND> kids;
    std::vector<RECT> boxes;
    for (HWND child = GetWindow(parent, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        if (!(GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) || GetDlgCtrlID(child) == IDC_PAGE_HOST) continue;
        kids.push_back(child);
        boxes.push_back(RectIn(child, parent));
    }
    for (size_t i = 0; i < kids.size(); ++i) {
        ++g.checks;
        const RECT& r = boxes[i];
        const std::wstring type = ClassOf(kids[i]);
        if (r.right <= r.left || r.bottom <= r.top) {
            Fail(L"collapsed control " + Describe(kids[i]));
            continue;
        }
        if (r.left < client.left || r.top < client.top || r.right > client.right || r.bottom > client.bottom)
            Fail(Fmt(L"%ls outside its parent: %ls in %ldx%ld", Describe(kids[i]).c_str(), Text(r).c_str(), client.right, client.bottom));
        if (const std::wstring problem = TextProblem(kids[i], type); !problem.empty())
            Fail(Describe(kids[i]) + L": " + problem);
        if (type == L"ListBox" && !(GetWindowLongPtrW(kids[i], GWL_STYLE) & LBS_NOINTEGRALHEIGHT))
            Warn(Describe(kids[i]) + L": list box without LBS_NOINTEGRALHEIGHT");
        if (type == L"SysTabControl32") CheckTabs(kids[i]);
    }
    for (size_t i = 0; i < kids.size(); ++i) {
        const bool groupI = IsGroupBox(kids[i]);
        if (IsGlyph(GetDlgCtrlID(kids[i]))) continue;
        for (size_t j = i + 1; j < kids.size(); ++j) {
            if (IsGlyph(GetDlgCtrlID(kids[j]))) continue;
            RECT common{};
            if (!IntersectRect(&common, &boxes[i], &boxes[j]) || common.right - common.left <= 1 || common.bottom - common.top <= 1) continue;
            const bool groupJ = IsGroupBox(kids[j]);
            const bool containsIJ = EqualRect(&common, &boxes[j]), containsJI = EqualRect(&common, &boxes[i]);
            if ((groupI && containsIJ) || (groupJ && containsJI)) continue;
            Fail(Fmt(L"%ls %ls overlaps %ls %ls", Describe(kids[i]).c_str(), Text(boxes[i]).c_str(), Describe(kids[j]).c_str(),
                     Text(boxes[j]).c_str()));
        }
    }
    if (recurse)
        for (HWND kid : kids)
            if (IsContainer(kid)) CheckContainer(kid, true);
}

// Records the rectangle of every visible descendant, to compare two visits of the same page.
void Descendants(HWND parent, std::map<HWND, RECT>& out) {
    for (HWND child = GetWindow(parent, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        if (!(GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE)) continue;
        out[child] = RectIn(child, parent);
        if (IsContainer(child)) Descendants(child, out);
    }
}

// Dialog units converted to pixels with the font of the page, horizontally and vertically.
int DluX(HWND page, int value) {
    RECT r{0, 0, value, 0};
    return MapDialogRect(page, &r) ? r.right : value;
}
int DluY(HWND page, int value) {
    RECT r{0, 0, 0, value};
    return MapDialogRect(page, &r) ? r.bottom : value;
}

// Bounding box and group boxes of the page, looking through nested dialogs (the Devices hub holds two panes).
void CollectContent(HWND parent, HWND page, RECT& content, std::vector<RECT>& groups) {
    for (HWND child = GetWindow(parent, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        if (!(GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) || IsGlyph(GetDlgCtrlID(child))) continue;
        if (ClassOf(child) == L"#32770" && GetWindow(child, GW_CHILD)) {
            CollectContent(child, page, content, groups);
            continue;
        }
        const RECT r = RectIn(child, page);
        content = {std::min(content.left, r.left), std::min(content.top, r.top), std::max(content.right, r.right),
                   std::max(content.bottom, r.bottom)};
        if (IsGroupBox(child)) groups.push_back(r);
    }
}

// One identical layout for every page: same size, same margins, content that follows the window.
// Tolerances: 2 px between the page and the page area, 1 px for the minimum size (464x251 dialog units) and the
// grid margins, 2 px for the gap between stacked groups (4 dialog units). When the window grew, the content must reach
// within 10 dialog units (width) or 8 dialog units (height) of the page edge, otherwise it did not follow the window.
void CheckPage(HWND dlg, HWND page, const Step& step, bool minimum) {
    RECT client{};
    GetClientRect(page, &client);
    const RECT frame = RectIn(page, dlg);
    ++g.checks;
    if (const HWND host = GetDlgItem(dlg, IDC_PAGE_HOST)) {
        const RECT area = RectIn(host, dlg);
        if (std::abs(frame.left - area.left) > 2 || std::abs(frame.top - area.top) > 2 || std::abs(frame.right - area.right) > 2 ||
            std::abs(frame.bottom - area.bottom) > 2)
            Fail(Fmt(L"the page %ls does not fill the page area %ls", Text(frame).c_str(), Text(area).c_str()));
    }
    const std::wstring key = step.name;
    // The first page seen at a size defines the page rectangle, every other page must match it exactly.
    if (const auto known = g.frames.find(key); known == g.frames.end()) g.frames[key] = frame;
    else if (!EqualRect(&known->second, &frame))
        Fail(Fmt(L"the page rectangle %ls differs from the other pages %ls", Text(frame).c_str(), Text(known->second).c_str()));

    // Every page must have installed a resize layout engine, and its client area must never be below the minimum
    // that this engine computes (otherwise controls would be squeezed over each other).
    layout::PageLayout* engine = layout::Find(page);
    if (!engine) {
        Fail(L"the page has no resize layout (layout::Install)");
    } else {
        const SIZE least = engine->MinimumSize();
        if (client.right < least.cx || client.bottom < least.cy)
            Fail(Fmt(L"page %ldx%ld is smaller than its layout minimum %ldx%ld", client.right, client.bottom, least.cx, least.cy));
    }

    // The design size of a page is 464x251 dialog units at the minimum window size.
    RECT template_{0, 0, 464, 251};
    if (minimum && MapDialogRect(page, &template_) &&
        (std::abs(client.right - template_.right) > 1 || std::abs(client.bottom - template_.bottom) > 1))
        Fail(Fmt(L"the minimum page size is %ldx%ld px, not 464x251 dialog units (%ldx%ld px)", client.right, client.bottom,
                 template_.right, template_.bottom));

    RECT content{LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN};
    std::vector<RECT> groups;
    CollectContent(page, page, content, groups);
    if (content.left == LONG_MAX) {
        Fail(L"the page has no visible control");
    } else if (minimum) {
        if (content.left < DluX(page, 7) - 1 || content.top < DluY(page, 2) - 1)
            Warn(Fmt(L"content starts at %ld,%ld px, the grid starts at 7,2 dlu (%d,%d px)", content.left, content.top, DluX(page, 7), DluY(page, 2)));
        for (const RECT& r : groups) {
            const int left = static_cast<int>(r.left);
            if (std::abs(left - DluX(page, 7)) > 1 && std::abs(left - DluX(page, 235)) > 1)
                Warn(Fmt(L"group at x=%d px is not on the grid columns (7 or 235 dlu = %d or %d px)", left, DluX(page, 7), DluX(page, 235)));
            for (const RECT& other : groups) {
                const bool below = other.top >= r.bottom && other.left < r.right && other.right > r.left;
                if (below && other.top - r.bottom > 0 && std::abs((other.top - r.bottom) - DluY(page, 4)) > 2) {
                    bool nearest = true;
                    for (const RECT& between : groups)
                        if (between.top >= r.bottom && between.top < other.top && between.left < r.right && between.right > r.left) nearest = false;
                    if (nearest)
                        Warn(Fmt(L"gap of %ld px between two stacked groups, the grid uses 4 dlu (%d px)", other.top - r.bottom, DluY(page, 4)));
                }
            }
        }
    } else if (step.widthPercent != 100 || step.heightPercent != 100) {
        if (client.right - content.right > DluX(page, 10) && step.widthPercent != 100)
            Fail(Fmt(L"the content stops at x=%ld of %ld px: it does not follow the window width", content.right, client.right));
        if (client.bottom - content.bottom > DluY(page, 8) && step.heightPercent != 100)
            Fail(Fmt(L"the content stops at y=%ld of %ld px: it does not follow the window height", content.bottom, client.bottom));
    }
    CheckContainer(page, true);
}

// The LAYOUT resource of a page lists how each control moves or stretches on resize: it must exist, have no row the
// loader rejected, and name only controls that are really on the page.
void CheckLayoutResource(HWND page, const PageEntry& entry) {
    size_t rejected = 0;
    const auto rows = layout::LoadLayout(GetModuleHandleW(nullptr), entry.id, &rejected);
    ++g.checks;
    if (rows.empty()) Fail(L"no LAYOUT resource");
    if (rejected) Fail(Fmt(L"the LAYOUT resource has %zu rejected rows", rejected));
    for (const layout::Anchor& row : rows)
        if (!GetDlgItem(page, row.id)) Fail(Fmt(L"LAYOUT row for a control that does not exist: id %d", row.id));
}

// A 32 bit top-down DIB section that owns its GDI handle; the pixels are read back to detect a blank capture.
struct Bitmap {
    HBITMAP handle = nullptr;
    void* bits = nullptr;
    int width = 0, height = 0;
    ~Bitmap() {
        if (handle) DeleteObject(handle);
    }
};

// Encodes the DIB as a 24 bit PNG with the Windows Imaging Component; false when any step of the chain fails.
bool SavePng(const Bitmap& image, const std::filesystem::path& file) {
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmap> bitmap;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> options;
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    const UINT width = static_cast<UINT>(image.width), height = static_cast<UINT>(image.height);
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
           SUCCEEDED(factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGR, width * 4, width * 4 * height,
                                                     static_cast<BYTE*>(image.bits), &bitmap)) &&
           SUCCEEDED(factory->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
           SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
           SUCCEEDED(encoder->CreateNewFrame(&frame, &options)) && SUCCEEDED(frame->Initialize(options.Get())) &&
           SUCCEEDED(frame->SetSize(width, height)) && SUCCEEDED(frame->SetPixelFormat(&format)) &&
           SUCCEEDED(frame->WriteSource(bitmap.Get(), nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

// Writes the window (frame included) as a PNG and reports a capture that is blank.
void Capture(HWND window, const std::wstring& name) {
    if (!g.shots) return;
    RECT frame{};
    GetWindowRect(window, &frame);
    Bitmap image;
    image.width = frame.right - frame.left;
    image.height = frame.bottom - frame.top;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = image.width;
    info.bmiHeader.biHeight = -image.height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    image.handle = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &image.bits, nullptr, 0);
    if (!image.handle) return Fail(L"screenshot: no bitmap");
    HDC dc = CreateCompatibleDC(nullptr);
    HGDIOBJ old = SelectObject(dc, image.handle);
    BOOL printed = FALSE;
    // A capture with fewer than 8 distinct colors among the sampled pixels (every 7th, at most 16 counted) is blank.
    std::set<UINT32> colors;
    // The first print of a window that DWM has not composed yet comes out black: wait once and print again.
    for (int attempt = 0; attempt < 2 && colors.size() < 8; ++attempt) {
        if (attempt) Pump(300);
        RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        printed = PrintWindow(window, dc, PW_RENDERFULLCONTENT);
        colors.clear();
        const auto* pixels = static_cast<const UINT32*>(image.bits);
        for (size_t i = 0; i < static_cast<size_t>(image.width) * image.height && colors.size() < 16; i += 7) colors.insert(pixels[i]);
    }
    SelectObject(dc, old);
    DeleteDC(dc);
    std::error_code ignored;
    std::filesystem::create_directories(g.directory, ignored);
    if (!printed || !SavePng(image, g.directory / (name + L".png"))) return Fail(L"screenshot: cannot write " + name);
    if (colors.size() < 8) Warn(L"the screenshot looks blank: " + name);
    ++g.images;
}

// Puts the studio window at a step size (a percentage of its minimum, or maximized) and lets the layout settle.
void Apply(HWND dlg, const SIZE& minimum, const Step& step) {
    if (IsZoomed(dlg)) ShowWindow(dlg, SW_RESTORE);
    if (!step.widthPercent) ShowWindow(dlg, SW_MAXIMIZE);
    else SetWindowPos(dlg, nullptr, 0, 0, MulDiv(minimum.cx, step.widthPercent, 100), MulDiv(minimum.cy, step.heightPercent, 100),
                      SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Pump(140);
}

// Selects a page like a click on its navigation entry (and its view button when the template is shared) and returns
// the page window, or null when it is not visible afterwards.
HWND ShowPage(HWND dlg, const PageEntry& entry) {
    SendMessageW(dlg, WM_COMMAND, static_cast<WPARAM>(entry.id), 0);
    if (entry.view) SendDlgItemMessageW(GetDlgItem(dlg, entry.id), entry.view, BM_CLICK, 0, 0);
    Pump(160);
    HWND page = FindById(dlg, entry.id);
    return page && IsWindowVisible(page) ? page : nullptr;
}

// Sets the prefix of every following message: language, page, step.
void SetWhere(const wchar_t* page, const wchar_t* step) { g.where = std::wstring(g.language) + L" " + page + L" " + step; }

// Checks the studio frame itself (outside the pages): its geometry and the presence of the always visible header
// controls (settings, power, section, status, page title, brand).
void CheckRoot(HWND dlg, const wchar_t* step) {
    SetWhere(L"frame", step);
    ++g.checks;
    CheckContainer(dlg, false);
    RECT client{};
    GetClientRect(dlg, &client);
    for (const int id : {IDC_SETTINGS, IDC_POWER, IDC_SECTION, IDC_STATUS, IDC_PAGE_TITLE, IDC_BRAND})
        if (const HWND header = GetDlgItem(dlg, id); !header || !IsWindowVisible(header)) Fail(Fmt(L"control %d of the frame is missing or hidden", id));
}

// The Settings window is a modal dialog owned by the studio: it is found among the thread windows by its opacity slider.
HWND FindSettings() {
    struct Query {
        HWND found;
    } query{nullptr};
    EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM data) -> BOOL {
        if (ClassOf(window) != L"#32770" || GetWindow(window, GW_OWNER) != g.studio || !GetDlgItem(window, IDC_SET_OPACITY)) return TRUE;
        reinterpret_cast<Query*>(data)->found = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&query));
    return query.found;
}

// Timer callback that runs inside the modal loop of the Settings window: checks it at its opening size and, when it is
// resizable, at the min, large and min sizes of its own minimum tracking size, then closes it with Cancel.
void CALLBACK VisitSettings(HWND, UINT, UINT_PTR timer, DWORD) {
    HWND dialog = FindSettings();
    if (!dialog) return;
    KillTimer(nullptr, timer);
    Pump(120);
    SetWhere(L"settings", L"initial");
    CheckContainer(dialog, true);
    Capture(dialog, L"settings-initial");
    if (GetWindowLongPtrW(dialog, GWL_STYLE) & WS_THICKFRAME) {
        MINMAXINFO limits{};
        SendMessageW(dialog, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&limits));
        RECT now{};
        GetWindowRect(dialog, &now);
        const SIZE least{std::max<LONG>(limits.ptMinTrackSize.x, 1), std::max<LONG>(limits.ptMinTrackSize.y, 1)};
        for (const Step& step : {kSteps[0], kSteps[3], kSteps[0]}) {
            SetWindowPos(dialog, nullptr, now.left, now.top, MulDiv(least.cx, step.widthPercent, 100), MulDiv(least.cy, step.heightPercent, 100),
                         SWP_NOZORDER | SWP_NOACTIVATE);
            Pump(120);
            SetWhere(L"settings", step.name);
            CheckContainer(dialog, true);
            Capture(dialog, std::wstring(L"settings-") + step.name);
        }
    }
    PostMessageW(dialog, WM_COMMAND, IDCANCEL, 0);
}

// Clicking Settings blocks in a modal loop, so a short timer is armed before the click: it fires inside that loop and
// runs the visit there.
void VisitSettingsWindow(HWND dlg) {
    const UINT_PTR timer = SetTimer(nullptr, 0, 60, VisitSettings);
    SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDC_SETTINGS, BN_CLICKED), reinterpret_cast<LPARAM>(GetDlgItem(dlg, IDC_SETTINGS)));
    KillTimer(nullptr, timer);
}

// The Player page rewrites its labels, buttons and lists for each source of its library. Each source is visited at the
// smallest size, where a long label has the least room, then the page returns to the first source.
void VisitPlayerSources(HWND dlg, const SIZE& minimum, int index, const PageEntry& entry) {
    Apply(dlg, minimum, kSteps[0]);
    HWND page = ShowPage(dlg, entry);
    HWND sources = page ? GetDlgItem(page, IDC_PLAYER_SOURCE) : nullptr;
    if (!sources) return Fail(L"the Player page has no source list");
    const auto choose = [&](int source) {
        SendMessageW(sources, CB_SETCURSEL, static_cast<WPARAM>(source), 0);
        SendMessageW(page, WM_COMMAND, MAKEWPARAM(IDC_PLAYER_SOURCE, CBN_SELCHANGE), reinterpret_cast<LPARAM>(sources));
        Pump(200);
    };
    const int count = static_cast<int>(SendMessageW(sources, CB_GETCOUNT, 0, 0));
    for (int source = 1; source < count; ++source) {
        choose(source);
        SetWhere(entry.name, Fmt(L"source %d", source).c_str());
        CheckPage(dlg, page, kSteps[0], true);
        Capture(dlg, Fmt(L"%02d-%ls-source%d-min", index, entry.name, source));
        ++g.visited;
    }
    choose(0);
}

// Main walk through the open studio window: window limits first (resizable, minimum tracking size not below the opening
// size, 2 px slack), then each page at each step with the layout, tolerance and drift checks, a live resize round
// trip, the frame at each size, and finally the Settings window.
void Explore() {
    HWND dlg = g.studio;
    SetWindowPos(dlg, nullptr, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    RECT start{};
    GetWindowRect(dlg, &start);
    MINMAXINFO limits{};
    SendMessageW(dlg, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&limits));
    SIZE minimum{start.right - start.left, start.bottom - start.top};
    SetWhere(L"frame", L"limits");
    ++g.checks;
    if (!(GetWindowLongPtrW(dlg, GWL_STYLE) & WS_THICKFRAME)) Fail(L"the studio window cannot be resized (no WS_THICKFRAME)");
    if (limits.ptMinTrackSize.x < minimum.cx - 2 || limits.ptMinTrackSize.y < minimum.cy - 2)
        Fail(Fmt(L"minimum tracking size %ldx%ld is below the opening size %ldx%ld: the window can be reduced under its content",
                 limits.ptMinTrackSize.x, limits.ptMinTrackSize.y, minimum.cx, minimum.cy));
    else minimum = {limits.ptMinTrackSize.x, limits.ptMinTrackSize.y};

    SetWindowPos(dlg, nullptr, 0, 0, minimum.cx - 120, minimum.cy - 90, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Pump(100);
    RECT shrunk{};
    GetWindowRect(dlg, &shrunk);
    if (shrunk.right - shrunk.left < minimum.cx - 2 || shrunk.bottom - shrunk.top < minimum.cy - 2)
        Warn(Fmt(L"SetWindowPos reduced the window to %ldx%ld, under its minimum %ldx%ld", shrunk.right - shrunk.left,
                 shrunk.bottom - shrunk.top, minimum.cx, minimum.cy));

    const bool maximizable = (GetWindowLongPtrW(dlg, GWL_STYLE) & WS_MAXIMIZEBOX) != 0;
    int index = 0;
    for (const PageEntry& entry : kPages) {
        ++index;
        std::map<HWND, RECT> firstMinimum;
        for (const Step& step : kSteps) {
            if (!step.widthPercent && !maximizable) continue;
            Apply(dlg, minimum, step);
            SetWhere(entry.name, step.name);
            HWND page = ShowPage(dlg, entry);
            if (!page) {
                Fail(L"the page is not shown");
                continue;
            }
            if (step.widthPercent == 100 && step.heightPercent == 100 && std::wstring(step.name) == L"min") {
                CheckLayoutResource(page, entry);
                if (entry.view == IDC_EQ_AUTO_VIEW) {
                    HWND pane = GetDlgItem(page, IDD_AUTOEQ);
                    if (!IsWindowVisible(pane)) Fail(L"Auto EQ is not visible inside Equalizer");
                    CheckLayoutResource(pane, {IDD_AUTOEQ, L"autoeq"});
                }
                Descendants(page, firstMinimum);
            }
            CheckPage(dlg, page, step, step.widthPercent == 100 && step.heightPercent == 100);
            if (std::wstring(step.name) == L"min-again") {
                std::map<HWND, RECT> later;
                Descendants(page, later);
                for (const auto& [window, before] : firstMinimum) {
                    const auto now = later.find(window);
                    if (now == later.end() || std::abs(now->second.left - before.left) > 1 || std::abs(now->second.top - before.top) > 1 ||
                        std::abs(now->second.right - before.right) > 1 || std::abs(now->second.bottom - before.bottom) > 1)
                        Fail(Describe(window) + L" does not come back to its minimum position after a resize");
                }
            }
            if (step.name == std::wstring(L"min") || step.name == std::wstring(L"large") || step.name == std::wstring(L"max"))
                Capture(dlg, Fmt(L"%02d-%ls-%ls", index, entry.name, step.name));
            ++g.visited;
        }
        // Resized while visible, then selected again: both paths must give the same geometry.
        SetWhere(entry.name, L"live");
        Apply(dlg, minimum, kSteps[0]);
        if (HWND page = ShowPage(dlg, entry)) {
            Apply(dlg, minimum, kSteps[3]);
            CheckPage(dlg, page, kSteps[3], false);
            Apply(dlg, minimum, kSteps[0]);
            CheckPage(dlg, page, kSteps[0], true);
        }
        if (entry.id == IDD_PLAYER) VisitPlayerSources(dlg, minimum, index, entry);
    }
    for (const Step& step : kSteps) {
        if (!step.widthPercent && !maximizable) continue;
        Apply(dlg, minimum, step);
        CheckRoot(dlg, step.name);
    }
    Apply(dlg, minimum, kSteps[0]);
    ShowPage(dlg, kPages[0]);
    VisitSettingsWindow(dlg);
}

// Timer callback started when the studio opens: waits until the window is visible, runs the whole visit once, then
// closes the studio so that RunStudio returns.
void CALLBACK Drive(HWND owner, UINT, UINT_PTR timer, DWORD) {
    if (!g.studio || !IsWindowVisible(g.studio)) return;
    KillTimer(owner, timer);
    Explore();
    g.explored = true;
    if (g.studio) SendMessageW(g.studio, WM_CLOSE, 0, 0);
}

// The Player page searches the web and the network when a source opens: during a visit no request leaves the process.
HRESULT OfflineTransport(const net::HttpRequest&, net::HttpResult&) { return HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE); }
std::vector<netmedia::Server> NoServers(netmedia::Kind, std::wstring&) { return {}; }

// Opens the studio in one UI language, runs the visit and tears down what the studio started (visualizer overlay,
// karaoke). A language without a catalog, or a studio that did not reach the end of the visit, is a failure.
bool VisitLanguage(const std::wstring& tag) {
    SetUiLanguage(tag);
    g.language = tag;
    g.directory = g.root / tag;
    g.frames.clear();
    g.where = tag;
    if (CurrentUiLanguage() != tag) {
        Fail(L"no catalog for this language");
        return false;
    }
    HWND owner = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, nullptr, nullptr);
    if (!owner) return false;
    g.explored = false;
    const bool opened = SetTimer(owner, 1, 50, Drive) && RunStudio(GetModuleHandleW(nullptr), owner, g.studio) == IDCANCEL;
    CloseVisualizerOverlay();
    karaoke::Shutdown();
    DestroyWindow(owner);
    g.where = tag;
    if (!opened || !g.explored) Fail(L"the studio did not run to the end of the visit");
    return opened && g.explored;
}

// Translates the command line request into catalog tags: all means every language choice except the first one (index
// 0, which is not a catalog), otherwise a comma-separated list; an empty request defaults to English.
std::vector<std::wstring> LanguageList(const std::wstring& request) {
    std::vector<std::wstring> tags;
    if (request == L"all") {
        for (DWORD choice = 1; choice < LanguageChoiceCount(); ++choice) tags.emplace_back(LanguageChoiceTag(choice));
        return tags;
    }
    std::wstringstream stream(request);
    std::wstring tag;
    while (std::getline(stream, tag, L',')) {
        if (!tag.empty()) tags.push_back(tag);
    }
    if (tags.empty()) tags.push_back(L"en");
    return tags;
}
} // namespace

// Entry point called by StudioTest: visits each requested language inside the isolated registry and prints a summary
// line. Returns true only when every visit ran and no check failed (warnings do not count).
bool RunGallery(const std::filesystem::path& directory, const std::wstring& languages, bool shots) {
    g = Gallery{};
    g.root = directory;
    g.shots = shots;
    std::error_code ignored;
    std::filesystem::create_directories(directory, ignored);
    g.log.open(directory / L"gallery.log", std::ios::binary | std::ios::trunc);
    const std::vector<std::wstring> tags = LanguageList(languages);
    // Not restored at the end: workers detached by the page may still be running.
    net::SetTransport(OfflineTransport);
    netmedia::SetDiscovery(NoServers);
    iptv::SetCacheDirectory(directory / L"iptv");
    const bool ran = RunIsolated([&] {
        const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES | ICC_TAB_CLASSES | ICC_STANDARD_CLASSES};
        InitCommonControlsEx(&controls);
        for (const std::wstring& tag : tags) VisitLanguage(tag);
        return true;
    });
    const bool ok = ran && !g.failures;
    const std::string summary = Utf8(Fmt(L"[%ls Gallery] %zu language(s), %d page visits, %d checks, %d warning(s), %d failure(s), %d image(s) in %ls",
                                         ok ? L"OK" : L"FAIL", tags.size(), g.visited, g.checks, g.warnings, g.failures, g.images,
                                         directory.c_str())) + "\n";
    std::fwrite(summary.data(), 1, summary.size(), stdout);
    if (g.log) g.log << summary;
    return ok;
}
