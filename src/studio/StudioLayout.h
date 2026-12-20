#pragma once
#include <windows.h>
#include <commctrl.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <vector>

// Resizable pages. Each dialog template IDD_x may be followed in MaximusAudio.rc by
//
//     IDD_x LAYOUT
//     BEGIN
//         IDC_LIST, 0, 0, 100, 100,
//         ...
//     END
//
// Every row is a control id followed by the share (percent, 0..100) of the window growth that its left, top, right
// and bottom edges follow: 0 keeps the edge where the template put it, 100 moves it with the window edge, 50 moves it
// by half. "0, 0, 100, 0" stretches a control horizontally, "100, 0, 100, 0" keeps it against the right edge,
// "0, 100, 100, 100" glues it to the bottom. The template size is the minimum size of the page.
//
// A control that has no row, typically a label with the id -1, follows the top-left corner of the group box (a listed
// BS_GROUPBOX control) that contains its center and otherwise stays where it is.
namespace maximus_studio::layout {

// How the edges of one control follow the growth of the page, in percent (see the format above); id is its control id.
struct Anchor {
    int id = 0;
    int left = 0, top = 0, right = 0, bottom = 0;
    bool operator==(const Anchor&) const = default;
};

inline constexpr wchar_t kResourceType[] = L"LAYOUT";
// A resource row is five 16-bit words: id, left, top, right, bottom.
inline constexpr size_t kRowBytes = 5 * sizeof(uint16_t);

// Parses the binary LAYOUT resource: rows of five 16-bit words (control id, then the left, top, right and bottom
// shares), as compiled from the text rows in MaximusAudio.rc.
// Rows with a null or -1 id, a share above 100 or an edge that would shrink the control are rejected (counted in
// `rejected`).
inline std::vector<Anchor> ParseLayout(const void* data, size_t bytes, size_t* rejected = nullptr) {
    std::vector<Anchor> anchors;
    size_t bad = 0;
    const auto* raw = static_cast<const unsigned char*>(data);
    for (size_t offset = 0; raw && offset + kRowBytes <= bytes; offset += kRowBytes) {
        uint16_t word[5];
        std::memcpy(word, raw + offset, sizeof(word));
        const bool valid = word[0] != 0 && word[0] != 0xFFFF && word[1] <= 100 && word[2] <= 100 && word[3] <= 100 &&
                           word[4] <= 100 && word[3] >= word[1] && word[4] >= word[2];
        if (valid) anchors.push_back({word[0], word[1], word[2], word[3], word[4]});
        else ++bad;
    }
    if (rejected) *rejected = bad + (raw ? (bytes % kRowBytes != 0) : 0);
    return anchors;
}

// Finds the LAYOUT resource that has the same id as the dialog template; an empty list when the dialog has none.
inline std::vector<Anchor> LoadLayout(HINSTANCE instance, int dialogId, size_t* rejected = nullptr) {
    if (rejected) *rejected = 0;
    if (HRSRC found = FindResourceW(instance, MAKEINTRESOURCEW(dialogId), kResourceType))
        if (HGLOBAL loaded = LoadResource(instance, found))
            return ParseLayout(LockResource(loaded), SizeofResource(instance, found), rejected);
    return {};
}

// Resizes the children of one page. At Attach time it remembers each child's rectangle (the design rectangle, at the
// DPI of that moment); on Resize every edge moves by its share of the growth beyond the minimum (template) size.
// UI thread only; the object is owned by the subclass installed by Install.
class PageLayout {
public:
    // Records the direct children of `page` at their current positions. The client size at this point, which must be
    // the template size, becomes the minimum size.
    bool Attach(HWND page, const std::vector<Anchor>& anchors) {
        page_ = nullptr;
        items_.clear();
        RECT client{};
        if (!page || !GetClientRect(page, &client)) return false;
        const UINT dpi = GetDpiForWindow(page);
        baseDpi_ = dpi ? dpi : 96;
        minimum_ = {client.right, client.bottom};

        struct Box {
            RECT rect;
            Anchor anchor;
        };
        std::vector<Box> groups;
        std::vector<Item> loose;
        for (HWND child = GetWindow(page, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            RECT rect{};
            if (!GetWindowRect(child, &rect)) continue;
            // Child rectangles are measured in screen coordinates: convert them to the client area of the page.
            MapWindowPoints(nullptr, page, reinterpret_cast<POINT*>(&rect), 2);
            const int id = GetDlgCtrlID(child);
            const auto listed = std::find_if(anchors.begin(), anchors.end(), [id](const Anchor& a) { return a.id == id; });
            if (listed == anchors.end()) {
                loose.push_back({child, rect, {}});
                continue;
            }
            items_.push_back({child, rect, *listed});
            if (IsGroupBox(child)) groups.push_back({rect, *listed});
        }
        // Second pass, once every group box is known: an unlisted control joins the smallest group box that contains
        // its center and copies that box's top-left anchors, so it keeps its place inside the box.
        for (Item& item : loose) {
            const POINT center{(item.design.left + item.design.right) / 2, (item.design.top + item.design.bottom) / 2};
            const Box* owner = nullptr;
            for (const Box& group : groups)
                if (PtInRect(&group.rect, center) && (!owner || Area(group.rect) < Area(owner->rect))) owner = &group;
            if (owner) {
                item.anchor.left = item.anchor.right = owner->anchor.left;
                item.anchor.top = item.anchor.bottom = owner->anchor.top;
            }
            items_.push_back(item);
        }
        page_ = page;
        return true;
    }

    size_t Count() const { return items_.size(); }

    // Smallest client size of the page, at the current DPI of its window.
    SIZE MinimumSize() const {
        const UINT dpi = Dpi();
        return {Scale(minimum_.cx, dpi), Scale(minimum_.cy, dpi)};
    }

    // Client size of the page; a size below the minimum is treated as the minimum.
    void Resize(int width, int height) {
        if (!page_ || width <= 0 || height <= 0 || items_.empty()) return;
        const UINT dpi = Dpi();
        const SIZE minimum = MinimumSize();
        const int growX = (std::max)(0, width - static_cast<int>(minimum.cx));
        const int growY = (std::max)(0, height - static_cast<int>(minimum.cy));
        std::vector<RECT> target;
        target.reserve(items_.size());
        for (const Item& item : items_) {
            const Anchor& a = item.anchor;
            target.push_back({Scale(item.design.left, dpi) + MulDiv(growX, a.left, 100),
                              Scale(item.design.top, dpi) + MulDiv(growY, a.top, 100),
                              Scale(item.design.right, dpi) + MulDiv(growX, a.right, 100),
                              Scale(item.design.bottom, dpi) + MulDiv(growY, a.bottom, 100)});
        }
        // Growth is the size beyond the minimum at the current DPI; each edge gets its percentage of it. Every child
        // moves in one deferred batch to avoid intermediate repaints, with plain SetWindowPos as the fallback.
        constexpr UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
        HDWP batch = BeginDeferWindowPos(static_cast<int>(items_.size()));
        for (size_t i = 0; batch && i < items_.size(); ++i)
            batch = DeferWindowPos(batch, items_[i].window, nullptr, target[i].left, target[i].top,
                                   target[i].right - target[i].left, target[i].bottom - target[i].top, flags);
        if (batch) {
            EndDeferWindowPos(batch);
        } else {
            for (size_t i = 0; i < items_.size(); ++i)
                SetWindowPos(items_[i].window, nullptr, target[i].left, target[i].top, target[i].right - target[i].left,
                             target[i].bottom - target[i].top, flags);
        }
        // Repaint the page and all its children so nothing is left at the old positions.
        RedrawWindow(page_, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }

private:
    struct Item {
        HWND window;
        RECT design; // client coordinates at baseDpi_
        Anchor anchor;
    };

    // A group box is a Button class window with the BS_GROUPBOX style; BS_TYPEMASK is needed because the button type
    // is a small number in the style bits, not a single flag.
    static bool IsGroupBox(HWND window) {
        wchar_t name[16]{};
        GetClassNameW(window, name, static_cast<int>(std::size(name)));
        return lstrcmpiW(name, L"Button") == 0 && (GetWindowLongPtrW(window, GWL_STYLE) & BS_TYPEMASK) == BS_GROUPBOX;
    }
    static LONG Area(const RECT& r) { return (r.right - r.left) * (r.bottom - r.top); }
    // Rectangles are stored at baseDpi_ and rescaled when the window moves to a monitor with another DPI.
    UINT Dpi() const {
        const UINT dpi = page_ ? GetDpiForWindow(page_) : 0;
        return dpi ? dpi : baseDpi_;
    }
    int Scale(LONG value, UINT dpi) const { return dpi == baseDpi_ ? static_cast<int>(value) : MulDiv(static_cast<int>(value), static_cast<int>(dpi), static_cast<int>(baseDpi_)); }

    HWND page_ = nullptr;
    SIZE minimum_{};
    UINT baseDpi_ = 96;
    std::vector<Item> items_;
};

namespace detail {

// Arbitrary id of the layout subclass (the ASCII letters LAYO), unique per window with SetWindowSubclass.
inline constexpr UINT_PTR kSubclassId = 0x4C41594F;

// The PageLayout is the subclass data. It resizes the children on WM_SIZE (not while minimized, when the client area is
// empty) and on WM_DPICHANGED_AFTERPARENT, which a child receives after its parent moved to a monitor with another DPI.
// It is released with the window (WM_NCDESTROY).
inline LRESULT CALLBACK PageSubclass(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR data) {
    auto* layout = reinterpret_cast<PageLayout*>(data);
    switch (message) {
    case WM_NCDESTROY:
        RemoveWindowSubclass(window, PageSubclass, id);
        delete layout;
        break;
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) layout->Resize(LOWORD(lParam), HIWORD(lParam));
        break;
    case WM_DPICHANGED_AFTERPARENT: {
        RECT client{};
        GetClientRect(window, &client);
        layout->Resize(client.right, client.bottom);
        break;
    }
    }
    return DefSubclassProc(window, message, wParam, lParam);
}

} // namespace detail

// The layout of a page installed with Install, or null.
inline PageLayout* Find(HWND page) {
    DWORD_PTR data = 0;
    return page && GetWindowSubclass(page, detail::PageSubclass, detail::kSubclassId, &data) ? reinterpret_cast<PageLayout*>(data)
                                                                                               : nullptr;
}

// Lays the children of `page` out on every WM_SIZE with the LAYOUT resource of `dialogId`. Call it once the page
// has all its children (end of WM_INITDIALOG), while it still has its template size. The layout is released with the
// window.
inline bool Install(HWND page, int dialogId, HINSTANCE instance = nullptr) {
    if (!page || Find(page)) return false;
    auto layout = std::make_unique<PageLayout>();
    if (!layout->Attach(page, LoadLayout(instance ? instance : GetModuleHandleW(nullptr), dialogId))) return false;
    if (!SetWindowSubclass(page, detail::PageSubclass, detail::kSubclassId, reinterpret_cast<DWORD_PTR>(layout.get()))) return false;
    layout.release();
    return true;
}

} // namespace maximus_studio::layout
