#pragma once
// Cursor auto-hide for the full-screen video and visualizer windows (VideoPanel.cpp, Visualizer.cpp). The class
// subclasses the window, hides the arrow after two seconds without mouse movement and shows it again on the next
// movement. Header only, UI thread only; one instance per full-screen window.

#include <windows.h>
#include <commctrl.h>
#include <windowsx.h>

namespace maximus_studio {

// Only override the cursor over the full-screen window, never the thread's ShowCursor count.
class FullScreenCursor {
public:
    void Enter(HWND window) {
        if (!SetWindowSubclass(window, Proc, kTimer, reinterpret_cast<DWORD_PTR>(this))) {
            OutputDebugStringW(L"Maximus Audio: cannot attach the full-screen cursor handler.\n");
            return;
        }
        Hide(window);
    }

    void Leave(HWND window) {
        RemoveWindowSubclass(window, Proc, kTimer);
        Restore(window);
    }

private:
    // The subclass id doubles as the timer id (the ASCII codes of CURS). The cursor object must outlive the subclass:
    // it is removed by Leave or by WM_DESTROY.
    static constexpr UINT_PTR kTimer = 0x43555253;
    static constexpr UINT kIdleMs = 2000;
    POINT last_{};
    bool visible_ = false;

    // Hides the cursor only when this window is active and the pointer is over it, so that other applications and
    // dialogs keep their arrow.
    void Hide(HWND window) {
        KillTimer(window, kTimer);
        visible_ = false;
        if (GetCursorPos(&last_) && GetActiveWindow() == window && GetAncestor(WindowFromPoint(last_), GA_ROOT) == window)
            SetCursor(nullptr);
    }

    void Restore(HWND window) {
        KillTimer(window, kTimer);
        if (!GetCursor()) SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }

    void Move(HWND window, POINT point) {
        // Windows also sends mouse messages on layout changes, without any physical movement.
        if (point.x == last_.x && point.y == last_.y) return;
        last_ = point;
        visible_ = true;
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        // Re-arming the same timer restarts the delay, so WM_TIMER only arrives after kIdleMs without movement.
        if (!SetTimer(window, kTimer, kIdleMs, nullptr))
            OutputDebugStringW(L"Maximus Audio: cannot start the full-screen cursor timer.\n");
    }

    // Subclass procedure: the cursor is hidden by answering WM_SETCURSOR with a null cursor while visible_ is false.
    static LRESULT CALLBACK Proc(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR data) {
        auto& cursor = *reinterpret_cast<FullScreenCursor*>(data);
        switch (message) {
        case WM_SETCURSOR:
            // DefWindowProc forwards this from child windows, including the video surface.
            if (LOWORD(lParam) == HTCLIENT && GetActiveWindow() == window) {
                POINT point{};
                if (GetCursorPos(&point)) cursor.Move(window, point);
                if (!cursor.visible_) {
                    SetCursor(nullptr);
                    return TRUE;
                }
            }
            break;
        case WM_MOUSEMOVE: {
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (GetActiveWindow() == window && ClientToScreen(window, &point)) cursor.Move(window, point);
            break;
        }
        case WM_TIMER:
            if (wParam == kTimer) {
                cursor.Hide(window);
                return 0;
            }
            break;
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) cursor.Restore(window);
            else cursor.Hide(window);
            break;
        case WM_DESTROY:
            cursor.Leave(window);
            break;
        }
        return DefSubclassProc(window, message, wParam, lParam);
    }
};

} // namespace maximus_studio
