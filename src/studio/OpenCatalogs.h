#pragma once
// Open catalogs of the Player, searched through their public, documented APIs (no key, no account), whose media play in
// the Media Engine like any link (see docs/Licenses-and-Third-Party-Services.md):
// - Podcasts: the Apple Podcasts directory (iTunes Search API, entity=podcastEpisode). Only directory data comes from
//   Apple; every episode is read from its publisher's own server, as any podcast app does. Store previews are not used.
// - Audius: an open music platform whose REST API is meant for other apps (search, trending, stream); every request
//   names the app (app_name). The stream address redirects to a signed copy valid for minutes, so it is only followed
//   when the track is played.
// - Internet Archive: a non-profit library (advancedsearch, then the metadata of the item played); an item becomes a
//   playlist of its audio files, or of its videos when it has no audio. Each item carries its own rights.
#include "MediaLinks.h"
#include "Network.h"
#include "OnlineServices.h"

#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::online {

inline constexpr wchar_t kAudiusApp[] = L"MaximusAudio";
inline constexpr wchar_t kAudiusApi[] = L"https://api.audius.co/v1/";

bool IsCatalog(Service service); // Podcasts, Audius, Archive: official open APIs, no key

std::wstring PodcastSearchUrl(std::wstring_view query, int count = 25);
std::vector<SearchResult> ParsePodcastEpisodes(const net::JsonValue& json);

std::wstring AudiusSearchUrl(std::wstring_view query, int count = 25);
std::wstring AudiusTrendingUrl(int count = 30);
std::wstring AudiusStreamUrl(std::wstring_view id); // empty if `id` is not an Audius track id
std::vector<SearchResult> ParseAudiusTracks(const net::JsonValue& json);

// Words of the query searched in the title, creator and subject of audio and video items, borrow-only items, TV news
// captures and items the Archive de-emphasizes left out; Lucene operators and special characters of the text escaped.
std::wstring ArchiveSearchUrl(std::wstring_view query, int count = 25);
std::vector<SearchResult> ParseArchiveSearch(const net::JsonValue& json);
bool IsArchiveIdentifier(std::wstring_view id);
std::wstring ArchiveItemUrl(std::wstring_view id);     // https://archive.org/details/<id>
std::wstring ArchiveIdentifier(std::wstring_view url); // id of an item page of archive.org, empty otherwise
std::wstring ArchiveMetadataUrl(std::wstring_view id);
// Playable files of an item (answer of the metadata API): the best available audio encoding per numbered track
// (VBR MP3 first, then other MP3, AAC, FLAC, Apple Lossless, WAVE, Ogg Vorbis last: Windows plays it only with an
// extension), or its videos (h.264, MPEG4, Matroska) when it has no audio. Private files and dark items are skipped.
std::vector<media::Entry> ParseArchiveFiles(const net::JsonValue& json, std::wstring_view id, size_t limit = media::kPlaylistEntries);

// Blocking (worker thread). Search: S_OK with `results` (empty: nothing found), or a failure with `error` set when the
// service explains it. An empty query browses Audius trending tracks; Podcasts and the Archive need a query. Archive
// items whose title or creator has every word of the query come before the others, each group in download order.
HRESULT CatalogSearch(Service service, std::wstring_view query, std::vector<SearchResult>& results, std::wstring& error);
// The playable files of an Archive item; HRESULT_FROM_WIN32(ERROR_NOT_FOUND) when it has none.
HRESULT ResolveArchive(std::wstring_view id, media::Playlist& playlist, std::wstring& error);

} // namespace maximus_studio::online
