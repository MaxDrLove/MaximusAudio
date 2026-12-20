#pragma once

#include <windows.h>

namespace maximus_studio::pages {

// The "Output options" dialog of the Effects tab (balance, loudness, mono, swap, limiter ceiling). Every change is stored
// after a short pause so that it can be heard while the dialog is open; Cancel stores the options the dialog opened with
// again. Returns true when OK kept options that differ from the ones the dialog opened with.
bool ShowOutputOptions(HWND owner);

} // namespace maximus_studio::pages
