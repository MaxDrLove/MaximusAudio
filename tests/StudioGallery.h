#pragma once
// Interface of the layout gallery of the studio test (implemented in StudioGallery.cpp, run by StudioTest with the
// --gallery switch, CTest name maximus_studio_gallery).
#include <filesystem>
#include <string>

// Opens the real studio and its Settings window in the current process (private registry views), visits every page at
// its minimum size, at a larger size and back, and checks the geometry of every visible control: inside its parent,
// not collapsed, not overlapping a sibling, text not clipped. The Player page is also visited in each of its sources;
// no request leaves the process. `languages` is a comma-separated list of catalog tags or
// "all"; with `shots` a PNG of the window is written to `directory` for each page and size.
bool RunGallery(const std::filesystem::path& directory, const std::wstring& languages, bool shots);
