#pragma once

#include <windows.h>

namespace maximus_studio::pages {

// Shows the modal free-proxy fallback dialog: consent switch, refresh and test of public proxy lists, and the list of
// proxies that passed. Must be called on the UI thread. Returns the DialogBoxParam result (IDCANCEL when closed, -1 on
// failure to open).
INT_PTR ShowProxies(HWND owner);

} // namespace maximus_studio::pages
