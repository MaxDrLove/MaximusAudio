#pragma once
// Editor of the tags of a media file: details, lyrics, cover art and custom fields of any format MediaTags.h reads
// (ID3, Vorbis comments, APEv2, MP4, ASF...). A modal dialog over `owner`.
#include <windows.h>

#include <filesystem>
#include <functional>

namespace maximus_studio::pages {

// `release` is called (UI thread) just before the file is written: whoever holds the file open lets go of it (the player
// stops reading it). True if the tags were saved.
bool EditTags(HWND owner, const std::filesystem::path& path, const std::function<void()>& release = {});

} // namespace maximus_studio::pages
