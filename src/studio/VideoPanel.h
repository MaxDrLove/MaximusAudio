#pragma once
// The surface moves between the panel and a separate or full-screen window without recreating the media engine or the
// web page: only its parent window changes.
#include <windows.h>

#include <string>
#include <string_view>

namespace maximus_studio::video {

inline constexpr wchar_t kPanelClass[] = L"MaximusAudio.VideoPanel";
// WM_COMMAND notifications sent to the panel's parent window (identifier: the panel's).
inline constexpr WORD kLayoutChanged = 1; // surface moved or resized: refit the picture
inline constexpr WORD kDoubleClicked = 2; // double-click on the picture
inline constexpr WORD kWindowClosed = 3;  // video window closed by the user (surface back in the panel)

bool Register(HINSTANCE instance);
HWND Surface(HWND panel);
void ShowText(HWND panel, std::wstring_view text); // idle: centered text on black, surface hidden
// Media without a picture (radio, audio files): the visualizer replaces the picture and the caption is drawn over it.
void ShowVisual(HWND panel, std::wstring_view caption);
bool Visual(HWND panel);
void ShowPicture(HWND panel);
bool Picture(HWND panel);
void EnableSubtitles(HWND panel, bool enabled); // reserves the subtitle band
bool SubtitlesEnabled(HWND panel);
void SetSubtitle(HWND panel, std::wstring_view text);
std::wstring Subtitle(HWND panel);

HWND Window(HWND panel); // separate video window, or nullptr
// Surface in a separate window: centered (960 x 580) or, if `compact` (DIP) is given, a picture of that size in the
// bottom-right corner of the screen, shown without taking focus (overlay).
bool Detach(HWND panel, SIZE compact = {});
void Attach(HWND panel);  // surface back in the panel
// Minimum picture size (DIP) in the separate window, enlarged if needed; {0, 0}: no requirement.
void SetMinimumPicture(HWND panel, SIZE minimum);
bool FullScreen(HWND panel);
// Full screen from the panel: separate window for the duration of full screen, then back in the panel.
bool SetFullScreen(HWND panel, bool full);

} // namespace maximus_studio::video
