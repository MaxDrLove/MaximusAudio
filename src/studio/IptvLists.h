#pragma once
// Free television channels by country and topic, from the Free-TV project (github.com/Free-TV/IPTV). The lists are read from
// the project each time they are opened; the last copy read is kept to work offline. An update (IptvUpdate.h) adds the
// lists of the iptv-org project (github.com/iptv-org/iptv) and keeps only the channels that answered.
#include "StudioCore.h"

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::iptv {

struct Country {
    const wchar_t* slug; // list file: playlists/playlist_<slug>.m3u8
    const wchar_t* code; // ISO 3166-1 alpha-2, as in the Windows region settings
    const wchar_t* name; // English; Tr translates it when it is shown
};
std::span<const Country> Countries();
const Country* FindCountry(std::wstring_view slug);
const Country* CountryByCode(std::wstring_view code); // case-insensitive
const Country* HomeCountry();                          // the user's Windows region, when it has a list

struct Topic {
    const wchar_t* slug;
    const wchar_t* name;
    const wchar_t* language; // iptv-org list of the same topic: ISO 639-3 language and category; nullptr: none
    const wchar_t* category;
};
std::span<const Topic> Topics();

// Address of a country or topic list; the list of every country when `slug` is empty.
std::wstring ListUrl(std::wstring_view slug);

// A list read by an update, in order of preference: a channel found in several keeps the entry of the first.
struct Source {
    std::wstring url;      // http(s) address or local path
    std::wstring category; // only the channels of this iptv-org category ("News"); empty: every channel
    bool dropGroup = false; // the group only repeats the country of a country list
    bool optional = false;  // a list the project may not have (HTTP 404): skipped without an error
};
// The Free-TV list, then the iptv-org list of the same country (countries/<code>.m3u) or of the same topic (the channels
// of one category in languages/<code>.m3u). The list of every country is Free-TV only: iptv-org has some 11,000 channels.
std::vector<Source> Sources(std::wstring_view slug);
std::wstring IptvOrgUrl(std::wstring_view path); // "countries/fr.m3u" -> https://iptv-org.github.io/iptv/countries/fr.m3u

// A channel title without the markers the projects add to it. Free-TV appends Ⓢ not HD, Ⓖ GeoIP-blocked, Ⓨ YouTube,
// Ⓓ Dailymotion; iptv-org the resolution "(720p)", "[Geo-blocked]" and "[Not 24/7]".
struct Channel {
    std::wstring name;
    bool sd = false, geoBlocked = false, youtube = false, dailymotion = false, partTime = false;
};
Channel Describe(std::wstring_view title);

// %LOCALAPPDATA%\MaximusAudio\Iptv\<slug>.m3u8 (all.m3u8 for every country); the directory can be moved by tests.
void SetCacheDirectory(std::filesystem::path directory);
bool WriteCache(std::wstring_view slug, std::string_view bytes);
bool ReadCache(std::wstring_view slug, std::string& bytes);

// The last update of a list, Iptv\Checked\<name>.m3u8: only channels that answered. `name`: the slug of a built-in list
// (empty: every country) or CheckedName of the address of a list added by the user.
std::wstring CheckedName(std::wstring_view link);
bool WriteChecked(std::wstring_view name, std::string_view bytes);
bool ReadChecked(std::wstring_view name, std::string& bytes, FILETIME* written = nullptr);
void RemoveChecked(std::wstring_view name);

} // namespace maximus_studio::iptv
