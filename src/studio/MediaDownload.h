// Download and conversion back end of the player page (save a direct media link to disk, convert a local file to
// another format). Both operations are synchronous and meant to run on a worker thread while the UI shows a modal
// progress dialog; they report progress and honour cancellation through the shared Progress object.
#pragma once
#include "Network.h"
#include <filesystem>
#include <shtypes.h>

namespace maximus_studio::download {

// Order is persisted in PlaybackOptions. Append new choices at the end.
inline constexpr COMDLG_FILTERSPEC kFormats[] = {
    {L"MP3", L"*.mp3"}, {L"AAC (M4A)", L"*.m4a"}, {L"FLAC", L"*.flac"},
    {L"WAV", L"*.wav"}, {L"WMA", L"*.wma"}, {L"MP4 (H.264)", L"*.mp4"}};

// Makes a string usable as a Windows file name: reserved characters become underscores, length is capped, and
// trailing dots, spaces or a dangling surrogate are dropped. Falls back to a default name when nothing is left.
std::wstring SafeFileName(std::wstring_view name);
// True for an http(s) link that points straight at a media file (not a web page), so it can be fetched as is.
bool DirectLink(std::wstring_view url);
// Synchronous worker operations. Progress is in bytes for downloads and percent for conversions.
using Progress = net::TransferProgress;
HRESULT Save(std::wstring url, const std::filesystem::path& destination, Progress& progress);
// Stop with progress.cancel.Cancel(): unlike a cancelled download, keep the audio received so far.
// A nonempty saved path on failure means an interrupted recording was recovered.
HRESULT RecordRadio(std::wstring url, std::wstring_view station, const std::filesystem::path& folder,
                    Progress& progress, std::filesystem::path& saved);
HRESULT Convert(const std::filesystem::path& source, const std::filesystem::path& destination, Progress& progress);

} // namespace maximus_studio::download
