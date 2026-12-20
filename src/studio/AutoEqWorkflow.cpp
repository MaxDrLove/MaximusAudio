// Implementation of the non-visual side of Auto EQ (see AutoEqWorkflow.h): reading and writing text files, texts and
// settings for the page, the headphone search and the online AutoEq catalog on GitHub, and names of measured devices.
// No window code lives here so that the tests can drive it. The online functions block on the network: they are meant
// for a worker thread and stop early through the net::Cancellation they receive.
#include "AutoEqWorkflow.h"
#include "Network.h"

#include "StudioCore.h"
#include "UnicodeText.h"

#include <algorithm>
#include <climits>

namespace maximus_studio::autoeq {
namespace {

// UTF-16 to UTF-8; returns an empty string for empty or implausibly long input or on conversion failure.
std::string ToUtf8(std::wstring_view wide) {
    if (wide.empty() || wide.size() > INT_MAX / 4) return {};
    const int length = static_cast<int>(wide.size());
    const int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, out.data(), size, nullptr, nullptr);
    return out;
}

// \\?\ form for the paths beyond MAX_PATH (the studio is not declared long-path aware).
std::wstring LongPath(const std::wstring& path) {
    if (path.size() < MAX_PATH - 20 || path.starts_with(L"\\\\?\\")) return path;
    const DWORD size = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (!size) return path;
    std::wstring full(size, L'\0');
    const DWORD written = GetFullPathNameW(path.c_str(), size, full.data(), nullptr);
    if (!written || written >= size) return path;
    full.resize(written);
    if (full.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + full.substr(2);
    return L"\\\\?\\" + full;
}

// Frequent misspellings of brand names in a search query (typed form, intended form); both are already folded.
struct Alias {
    const wchar_t* typed;
    const wchar_t* meant;
};
constexpr Alias kAliases[] = {{L"senheiser", L"sennheiser"}, {L"sennhieser", L"sennheiser"}, {L"senhieser", L"sennheiser"},
                              {L"beyerdinamic", L"beyerdynamic"}, {L"bayerdynamic", L"beyerdynamic"},
                              {L"audiotechnika", L"audiotechnica"}, {L"skulcandy", L"skullcandy"}};

} // namespace

std::string DecodeText(std::string_view bytes) { return ToUtf8(text::DecodeBytes(bytes)); }

// Whole file in memory, capped at kMaxTextFile. Opened with every sharing flag so that a file still open in the editor
// or another tool can be read. A file shortened while reading is accepted with what was read.
DWORD ReadTextFile(const std::wstring& path, std::string& utf8) {
    if (path.empty()) return ERROR_INVALID_PARAMETER;
    const HANDLE file = CreateFileW(LongPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    LARGE_INTEGER length{};
    DWORD error = GetFileSizeEx(file, &length) ? ERROR_SUCCESS : GetLastError();
    if (!error && static_cast<unsigned long long>(length.QuadPart) > kMaxTextFile) error = ERROR_FILE_TOO_LARGE;
    std::string bytes;
    if (!error) {
        bytes.resize(static_cast<size_t>(length.QuadPart));
        size_t done = 0;
        while (done < bytes.size()) {
            DWORD got = 0;
            if (!ReadFile(file, bytes.data() + done, static_cast<DWORD>(bytes.size() - done), &got, nullptr)) {
                error = GetLastError();
                break;
            }
            if (!got) break; // shortened meanwhile
            done += got;
        }
        bytes.resize(done);
    }
    CloseHandle(file);
    if (error) return error;
    utf8 = DecodeText(bytes);
    return ERROR_SUCCESS;
}

// The temporary file name carries the process id so two instances never write the same temporary file. Data is flushed
// to disk before the atomic replace; the temporary file is removed again on any failure.
DWORD WriteTextFile(const std::wstring& path, std::string_view bytes) {
    if (path.empty()) return ERROR_INVALID_PARAMETER;
    if (bytes.size() > kMaxTextFile) return ERROR_FILE_TOO_LARGE;
    const std::wstring target = LongPath(path);
    const std::wstring temporary = LongPath(path + L"." + std::to_wstring(GetCurrentProcessId()) + L".maximus.tmp");
    const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD error = ERROR_SUCCESS;
    for (size_t done = 0; done < bytes.size() && !error;) {
        DWORD wrote = 0;
        if (!WriteFile(file, bytes.data() + done, static_cast<DWORD>(bytes.size() - done), &wrote, nullptr)) error = GetLastError();
        else if (!wrote) error = ERROR_WRITE_FAULT;
        done += wrote;
    }
    if (!error && !FlushFileBuffers(file)) error = GetLastError();
    CloseHandle(file);
    if (!error && !MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) error = GetLastError();
    if (error) DeleteFileW(temporary.c_str());
    return error;
}

// Page choices (combo box indices) to optimizer settings. Indices are clamped so a stale or corrupt saved value can
// never select an unknown target or model; fs (sample rate in Hz) is only taken when positive.
maximus_autoeq::Settings MakeSettings(int targetIndex, int modelIndex, int filtersIndex, double fs) {
    maximus_autoeq::Settings settings;
    settings.target = static_cast<maximus_autoeq::Target>(std::clamp(targetIndex, 0, static_cast<int>(maximus_autoeq::Target::Custom)));
    settings.model = static_cast<maximus_autoeq::Model>(std::clamp(modelIndex, 0, static_cast<int>(maximus_autoeq::Model::ShelvesPeaking)));
    settings.filters = std::clamp(filtersIndex, 0, kFilterChoices - 1) + kMinFilters;
    if (fs > 0.0) settings.fs = fs;
    return settings;
}

std::wstring StatusText(maximus_autoeq::Status status, const maximus_autoeq::Result& result) {
    switch (status) {
    case maximus_autoeq::Status::Ok:
        // Constraints (gain and Q limits, filter count) may leave the error slightly worse than before: say so
        // when it grew by more than 0.005 dB instead of claiming an optimization.
        if (result.deviation_after > result.deviation_before + 0.005)
            return TrFormat(L"Completed with constraints: deviation %.2f to %.2f dB.", result.deviation_before, result.deviation_after);
        return TrFormat(L"Optimized: deviation %.2f to %.2f dB.", result.deviation_before, result.deviation_after);
    case maximus_autoeq::Status::NoCorrection: return Tr(L"No EQ correction is needed.");
    case maximus_autoeq::Status::TooFewPoints:
        return TrFormat(L"Not enough valid frequency points (%u required).", static_cast<unsigned>(maximus_autoeq::kMinPoints));
    case maximus_autoeq::Status::NoCustomTarget: return Tr(L"Load a target curve before optimizing.");
    case maximus_autoeq::Status::Cancelled: return Tr(L"Optimization cancelled.");
    case maximus_autoeq::Status::RangeTooNarrow: break;
    }
    return Tr(L"The measurement range is not wide enough to optimize.");
}

// Short code of a filter type as shown in the list: PK peaking, LS low shelf, HS high shelf, HP high-pass, LP low-pass.
const wchar_t* FilterKind(const MaximusPeqFilter& filter) {
    switch (filter.type) {
    case MAXIMUS_PEQ_PEAK: return L"PK";
    case MAXIMUS_PEQ_LOW_SHELF: return L"LS";
    case MAXIMUS_PEQ_HIGH_SHELF: return L"HS";
    case MAXIMUS_PEQ_HIGH_PASS: return L"HP";
    default: return L"LP";
    }
}

// Filters store Q in hundredths and gain in tenths of a dB (integers, as in the saved settings): convert for display.
std::wstring FilterRow(const MaximusPeqFilter& filter) {
    const double q = filter.q_hundredths / 100.0;
    if (!maximus_peq::uses_gain(filter.type)) return TrFormat(L"%ls  %u Hz   Q %.2f", FilterKind(filter), filter.hz, q);
    return TrFormat(L"%ls  %u Hz   Q %.2f   %+.1f dB", FilterKind(filter), filter.hz, q, filter.gain_tenths / 10.0);
}

std::wstring PresetKey(std::wstring_view name) { return text::FoldKey(name); }

// Search terms of a query: words folded to a comparable form, with known misspellings of brands corrected.
std::vector<std::wstring> PresetTerms(std::wstring_view query) {
    std::vector<std::wstring> terms;
    for (const std::wstring& word : text::Words(text::CleanQuery(query))) {
        std::wstring key = text::FoldKey(word);
        if (key.empty()) continue; // "-", "/", an emoji: nothing to look for
        for (const Alias& alias : kAliases)
            if (key == alias.typed) key = alias.meant;
        terms.push_back(std::move(key));
    }
    return terms;
}

// A preset matches when its folded name contains every term, in any order. No terms matches everything.
bool PresetMatches(std::wstring_view key, const std::vector<std::wstring>& terms) {
    return std::ranges::all_of(terms, [&](const std::wstring& term) { return key.find(term) != std::wstring_view::npos; });
}

// Guesses the headphone model from a Windows endpoint name so the catalog search can start filled in. Steps: for a
// trailing parenthesis, keep its content when the text before it has no digit (a generic name such as Headphones) and
// otherwise keep the text before it; drop a leading duplicate-device counter such as 2 followed by a dash; drop Bluetooth
// profile suffixes (Stereo, Hands-Free).
std::wstring ModelQuery(std::wstring_view endpoint) {
    std::wstring model = text::CleanQuery(endpoint);
    const auto start = model.find(L" (");
    if (start != model.npos && model.back() == L')') {
        const auto prefix = model.substr(0, start);
        if (prefix.find_first_of(L"0123456789") == prefix.npos)
            model = model.substr(start + 2, model.size() - start - 3);
        else model = prefix;
    }
    const auto dash = model.find(L"- ");
    if (dash != model.npos && dash && model.find_first_not_of(L"0123456789") == dash) model.erase(0, dash + 2);
    for (const auto suffix : {L" Stereo", L" Hands-Free AG Audio", L" Hands-Free"}) {
        const auto len = wcslen(suffix);
        if (model.size() > len && !_wcsicmp(model.c_str() + model.size() - len, suffix)) model.resize(model.size() - len);
    }
    return text::CleanQuery(model);
}

namespace {
// Base address of the AutoEq results tree (raw files of the public AutoEq GitHub repository); paths from the index
// are appended to it.
constexpr wchar_t kResults[] = L"https://raw.githubusercontent.com/jaakkopasanen/AutoEq/master/results/";

// Accepts only a relative path of exactly three segments (source, form, name) from the index. Everything that could
// leave the results folder or change the request is refused: empty or oversize paths, a leading or trailing slash,
// double slashes, dot-dot, backslash, query or fragment characters, colon, spaces, control characters, and percent escapes
// that decode to a control character, a slash, a backslash, a dot or a percent sign.
bool ProfilePath(std::wstring_view path) {
    if (path.empty() || path.size() > 1024 || path.front() == L'/' || path.back() == L'/' ||
        std::count(path.begin(), path.end(), L'/') != 2 || path.find(L"//") != path.npos ||
        path.find(L"..") != path.npos || path.find_first_of(L"\\?#:\t\r\n ") != path.npos) return false;
    for (size_t i = 0; i < path.size(); ++i) {
        if (path[i] < 32) return false;
        if (path[i] != L'%') continue;
        if (i + 2 >= path.size() || !iswxdigit(path[i + 1]) || !iswxdigit(path[i + 2])) return false;
        const auto byte = std::wcstoul(std::wstring(path.substr(i + 1, 2)).c_str(), nullptr, 16);
        if (byte < 32 || byte == '/' || byte == '\\' || byte == '.' || byte == '%') return false;
        i += 2;
    }
    return true;
}

// One GET below kResults. Requires HTTP 200 and a non-empty body of at most `limit` bytes (a larger answer is an error
// rather than silently truncated data). The 15 second timeout applies to the request, and it can be cancelled.
HRESULT Fetch(std::wstring relative, size_t limit, net::Cancellation& cancel, std::string& bytes) {
    if (cancel.Cancelled()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    net::HttpResult response;
    const HRESULT hr = net::HttpSend({.url = kResults + relative, .accept = L"text/plain", .maxBytes = limit,
                                      .timeoutMs = 15000, .cancel = &cancel}, response);
    if (FAILED(hr)) return hr;
    if (response.status != 200) return HRESULT_FROM_WIN32(ERROR_BAD_NET_RESP);
    if (response.body.empty() || response.body.size() > limit) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    bytes = std::move(response.body);
    return S_OK;
}
}

// Downloads INDEX.md (at most 4 MiB) and keeps its list lines of the form: dash, bracketed name, the relative path in
// parentheses starting with dot-slash, optionally followed by the word by and the source. A bad line is skipped; the
// whole result is refused when empty or beyond 30000 entries. `entries` is only replaced on success.
HRESULT OnlineIndex(std::vector<OnlinePreset>& entries, net::Cancellation& cancel) {
    std::string bytes;
    HRESULT hr = Fetch(L"INDEX.md", 4u << 20, cancel, bytes);
    if (FAILED(hr)) return hr;
    std::vector<OnlinePreset> parsed;
    std::string_view rest = bytes;
    while (!rest.empty()) {
        if (cancel.Cancelled()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        auto line = rest.substr(0, rest.find('\n'));
        rest.remove_prefix(std::min(rest.size(), line.size() + 1));
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (!line.starts_with("- [") || line.size() > 2048) continue;
        const auto split = line.find("](./");
        const auto by = line.rfind(") by ");
        const auto end = by != line.npos ? by : line.rfind(')');
        if (split == line.npos || split <= 3 || end == line.npos || end <= split + 4) continue;
        auto path = net::Utf8ToWide(line.substr(split + 4, end - split - 4));
        if (!ProfilePath(path)) continue;
        auto name = net::Utf8ToWide(line.substr(3, split - 3));
        if (name.empty() || name.size() > 256) continue;
        auto source = by != line.npos ? net::Utf8ToWide(line.substr(by + 5)) : path.substr(0, path.find(L'/'));
        parsed.push_back({std::move(name), std::move(source), std::move(path)});
        if (parsed.size() > 30000) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    }
    if (parsed.empty()) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    entries = std::move(parsed);
    return S_OK;
}

// Parametric EQ text file (at most 64 KiB) of one catalog entry: it sits in the entry folder and is named after the
// last segment of the path followed by a space and ParametricEQ.txt (the space is sent percent-encoded).
HRESULT OnlineFilters(const std::wstring& path, std::string& filters, net::Cancellation& cancel) {
    if (!ProfilePath(path)) return E_INVALIDARG;
    return Fetch(path + L"/" + path.substr(path.rfind(L'/') + 1) + L"%20ParametricEQ.txt", 64u << 10, cancel, filters);
}

std::wstring CleanDeviceName(std::wstring_view typed) { return text::CleanQuery(typed); }

bool ValidDeviceName(std::wstring_view name) {
    if (name.empty() || name.size() > kMaxDeviceName || !text::IsWellFormed(name)) return false;
    if (text::IsSpace(name.front()) || text::IsSpace(name.back())) return false;
    return std::ranges::none_of(name, [](wchar_t c) { return c == L'\\' || text::IsInvisible(c) || (c != L' ' && text::IsSpace(c)); });
}

void SortNames(std::vector<std::wstring>& names) {
    std::ranges::sort(names, [](const std::wstring& a, const std::wstring& b) { return text::CompareNames(a, b) < 0; });
}

} // namespace maximus_studio::autoeq
