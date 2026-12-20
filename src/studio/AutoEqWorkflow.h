#pragma once
// Auto EQ around the optimizer (AutoEq.h): the files it reads and writes, the texts and settings of the page, the search
// in the headphone catalog and the names of measured devices. Kept apart from the dialogs so the tests drive it directly.
#include "AutoEq.h"

#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::net { class Cancellation; }

namespace maximus_studio::autoeq {

// 32 MiB: far beyond any measurement (kMaxPoints lines) or filter file, small enough to read at once.
inline constexpr size_t kMaxTextFile = 32u << 20;
// Text of a measurement or filter file, as UTF-8: UTF-8 with or without BOM, UTF-16 LE or BE (with a BOM, or recognized
// by its NUL bytes, as some tools write it), otherwise the ANSI code page of Windows (older REW and Java exports).
std::string DecodeText(std::string_view bytes);
// Reads `path` (long paths too) and decodes it; ERROR_FILE_TOO_LARGE beyond kMaxTextFile.
DWORD ReadTextFile(const std::wstring& path, std::string& utf8);
// Writes through a temporary file of the same folder, then replaces `path`: a failure leaves the old file whole.
DWORD WriteTextFile(const std::wstring& path, std::string_view bytes);

// Choices of the page: target (0 flat, 1 house curve, 2 custom file, 3 and more: catalog targets, which are custom
// curves), model (Model order) and number of filters (index 0 is 3 filters, up to kFilterChoices).
inline constexpr int kMinFilters = 3, kFilterChoices = 8;
inline constexpr int kDefaultFiltersIndex = 4; // 7 filters, the AutoEQ default
maximus_autoeq::Settings MakeSettings(int targetIndex, int modelIndex, int filtersIndex, double fs);
// What the status line says once the optimizer returns (translated).
std::wstring StatusText(maximus_autoeq::Status status, const maximus_autoeq::Result& result);
const wchar_t* FilterKind(const MaximusPeqFilter& filter); // PK, LS, HS, HP, LP
// Row of the filter list (translated); high- and low-pass filters have no gain, so none is shown.
std::wstring FilterRow(const MaximusPeqFilter& filter);

// Headphone catalog: every word of the query, folded (text::FoldKey) and with common misspellings of brands fixed, must
// appear in the folded preset name. "rode nth" finds "RØDE NTH-100", "ｓｅｎｎｈｅｉｓｅｒ hd650" finds "Sennheiser HD 650".
std::wstring PresetKey(std::wstring_view name);
std::vector<std::wstring> PresetTerms(std::wstring_view query);
bool PresetMatches(std::wstring_view key, const std::vector<std::wstring>& terms);
std::wstring ModelQuery(std::wstring_view endpoint);
struct OnlinePreset {
    std::wstring name, source, path;
};
HRESULT OnlineIndex(std::vector<OnlinePreset>& entries, net::Cancellation& cancel);
HRESULT OnlineFilters(const std::wstring& path, std::string& filters, net::Cancellation& cancel);

// Names of measured devices (registry key names): NFC, Unicode spaces trimmed and joined, invisible characters removed.
// Valid: 1 to kMaxDeviceName UTF-16 units, no backslash, no control character, no lone surrogate, and already clean.
inline constexpr size_t kMaxDeviceName = 80;
std::wstring CleanDeviceName(std::wstring_view typed);
bool ValidDeviceName(std::wstring_view name);
void SortNames(std::vector<std::wstring>& names); // order of the user locale, digits as numbers

} // namespace maximus_studio::autoeq
