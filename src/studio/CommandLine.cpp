// Command-line interface (RunCli, called from Main.cpp when arguments are given): status, default output, spatial
// sound, effects switch, output mode, profile, and --quit for the tray instance. It works on the registry settings
// and on Windows spatial sound, then asks a running tray (found by its window class) to refresh through WM_APP_REFRESH.
// Runs on the main thread of a GUI-subsystem executable, so it has to attach to the console of its parent itself.
#include "AudioDevices.h"

#include <objbase.h>

#include <algorithm>
#include <optional>
#include <string>

namespace maximus_studio {
namespace {

// Console writer for a program that is not built as a console application. When stdout is redirected (file or pipe)
// it writes UTF-8 bytes; when it is a console it uses WriteConsoleW; when there is no stdout at all it attaches to
// the console of the parent process and opens CONOUT$. The leading blank line then keeps the text off the prompt,
// which has already come back because the shell does not wait for a GUI program.
class Output {
public:
    Output() {
        HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);
        if (handle && handle != INVALID_HANDLE_VALUE && GetFileType(handle) != FILE_TYPE_UNKNOWN) {
            DWORD mode = 0;
            handle_ = handle;
            console_ = GetConsoleMode(handle, &mode) != 0;
        } else if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            handle = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
            if (handle != INVALID_HANDLE_VALUE) {
                handle_ = handle;
                console_ = owned_ = true;
                Write(L"\r\n");
            }
        }
    }
    ~Output() {
        if (owned_) CloseHandle(handle_);
    }
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;

    void Line(const std::wstring& text) { Write(text + L"\r\n"); }

    void Write(const std::wstring& text) {
        if (!handle_ || text.empty()) return;
        DWORD written = 0;
        if (console_) {
            WriteConsoleW(handle_, text.c_str(), static_cast<DWORD>(text.size()), &written, nullptr);
            return;
        }
        const int size = static_cast<int>(text.size());
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), size, nullptr, 0, nullptr, nullptr);
        std::string utf8(static_cast<size_t>(bytes), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), size, utf8.data(), bytes, nullptr, nullptr);
        WriteFile(handle_, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }

private:
    HANDLE handle_ = nullptr;
    bool console_ = false;
    bool owned_ = false;
};

// What the arguments asked for. An empty or unset field means the option was not given.
struct Options {
    bool status = false;
    bool quit = false;
    bool help = false;
    std::wstring spatial;
    std::wstring output;
    std::optional<DWORD> mode;
    std::optional<DWORD> profile;
    std::optional<bool> effects;
};

// Help: syntax (translated only when it names a parameter) and a description aligned in a column; a "\n" in the
// description continues on a line aligned under it.
struct UsageRow {
    const wchar_t* syntax;
    const wchar_t* text;
};

constexpr UsageRow kUsage[] = {
    {L"MaximusAudio.exe", TrNoop(L"starts the notification icon (spatial sound, output, mode, profile)")},
    {L"--status", TrNoop(L"outputs, mics, enhancement packs and Windows spatial sound")},
    {TrNoop(L"--quality <exact MMDevice id>"), TrNoop(L"reads the shared format and probes the driver without opening a stream")},
    {TrNoop(L"--spatial <choice>"), TrNoop(L"spatial sound for the default output: Maximus 3D OR a Windows format:")},
    {L"", L"maximus | off | sonic | atmos-headphones | atmos-hometheater |"},
    {L"", L"atmos-speakers | dts-headphonex | dts-x-ultra | dts-x-hometheater | {guid}"},
    {L"", TrNoop(L"(Maximus equalizer, preamp, effects and limiter stay on with Sonic,\nAtmos or DTS; only 3D rendering and the listening space are turned off)")},
    {L"--effects on|off", TrNoop(L"Maximus effects (equalizer, preamp, effects, limiter) on the default output")},
    {TrNoop(L"--output <name|guid|id>"), TrNoop(L"default audio output (applied before --spatial)")},
    {L"--mode binaural|speakers|transaural|crossfeed|soundbar|laptop|car|mono", L""},
    {L"--profile fidelity|immersion|competitive|dialogue|night|music|cinema|game|podcast|concert|god", L""},
    {L"--quit", TrNoop(L"closes the notification icon")},
};

// Prints the help table. Rows with an empty syntax continue the text of the row above; the description starts at
// column 33 (after two spaces of indent), a line break in the text restarts it at the same column.
void PrintUsage(Output& out) {
    constexpr size_t kColumn = 33;
    out.Line(Tr(L"Maximus Audio - notification icon and commands"));
    for (const UsageRow& row : kUsage) {
        std::wstring line = std::wstring(L"  ") + Tr(row.syntax);
        std::wstring_view text = Tr(row.text);
        while (!text.empty()) {
            line.resize(std::max(line.size() + 1, kColumn), L' ');
            const size_t end = text.find(L'\n');
            line += text.substr(0, end);
            if (end == std::wstring_view::npos) break;
            out.Line(line);
            line.clear();
            text.remove_prefix(end + 1);
        }
        out.Line(line);
    }
    out.Line(Tr(L"Exit codes: 0 success, 1 failure, 2 usage, 3 higher format detected (--quality)."));
}

// Accepts either the key of an item (key(index)), its number, or one of the aliases. Case is ignored.
std::optional<DWORD> ParseChoice(const std::wstring& value, DWORD count, const wchar_t* (*key)(DWORD),
                                 std::initializer_list<std::pair<const wchar_t*, DWORD>> aliases) {
    const std::wstring wanted = ToLower(value);
    for (DWORD index = 0; index < count; ++index) {
        if (wanted == key(index) || wanted == std::to_wstring(index)) return index;
    }
    for (const auto& [alias, index] : aliases) {
        if (wanted == alias) return index;
    }
    return std::nullopt;
}

// Message for a failed settings write; the settings live under HKLM. A missing key means the installation is broken
// and access denied means the installer did not grant access to the key; both messages tell the user to reinstall.
std::wstring SettingsError(LSTATUS status) {
    if (status == ERROR_FILE_NOT_FOUND) return Tr(L"Error: settings not found (HKLM\\SOFTWARE\\MaximusAudio); reinstall.");
    if (status == ERROR_ACCESS_DENIED) return Tr(L"Error: access to settings denied; reinstall with .\\MaximusAudio.ps1 Install.");
    return TrFormat(L"Error: settings not saved (code %ld).", static_cast<long>(status));
}

// The spatial option that is in effect for an output, as the keyword the command line accepts for it.
std::wstring SelectionKey(const Selection& selection) {
    if (selection.kind == SelectionKind::Maximus) return L"maximus";
    if (selection.kind == SelectionKind::Off) return L"off";
    const SpatialFormat* format = FindKnownFormat(selection.format);
    return format ? format->key : selection.format;
}

// Prints the error and returns the process exit code 1.
int SpatialError(Output& out, int status) {
    out.Line(TrFormat(L"Error: Windows refused the spatial sound change (%ls).", SpatialStatusName(status)));
    return 1;
}

// Passes a registry status through after printing its message, so callers can write: if (ReportSettings(...)) return 1.
LSTATUS ReportSettings(Output& out, LSTATUS status) {
    if (status != ERROR_SUCCESS) out.Line(SettingsError(status));
    return status;
}

// Only one spatial sound at a time: Maximus 3D or a Windows format. Maximus effects (equalizer, preamp,
// limiter) stay on with a Windows format; only Maximus 3D is turned off.
// Returns the exit code: 0 done, 1 failed, 2 unknown format (usage error). The order matters: when switching from
// Maximus 3D to a Windows format, the Maximus flag is cleared before Windows is asked, and restored if Windows refuses.
// Turning Maximus on first sets the Windows format to off, so the two renderers never run together.
int ApplySpatial(Output& out, const Endpoint& endpoint, const std::wstring& value) {
    std::wstring wanted = ToLower(value);
    // Several spellings mean off: a few words, or the all-zero GUID (which Windows uses for no spatial format).
    if (wanted == L"disabled" || wanted == L"none" ||
        (wanted != L"maximus" && !NormalizeGuid(wanted).empty() && IsNullGuid(wanted))) {
        wanted = L"off";
    }
    Settings settings;
    ReadSettings(settings);
    const SpatialInfo spatial = QuerySpatial(endpoint.id);

    if (wanted == L"maximus") {
        const auto setup = SpatialSetupFor(endpoint);
        if (setup == MaximusSpatialSetup::ChoosePack) {
            out.Line(TrFormat(L"Error: choose \"Maximus Audio\" in Settings > Sound > %ls > Audio enhancements (ms-settings:sound-properties?endpointId=%ls).",
                              endpoint.name.c_str(), endpoint.id.c_str()));
            return 1;
        }
        if (setup != MaximusSpatialSetup::Ready) {
            out.Line(SpatialSetupHint(endpoint));
            return 1;
        }
        if (!spatial.available) {
            out.Line(Tr(L"Windows spatial sound status is unavailable for this output."));
            return 1;
        }
        if (!spatial.defaultFormat.empty()) {
            const int status = SetSpatialFormatBlocking(endpoint.id, kSpatialOff);
            if (status != 0) return SpatialError(out, status);
        }
        if (ReportSettings(out, SetMaximusEnabled(endpoint.guid, true)) ||
            ReportSettings(out, SetSpatialEnabled(endpoint.guid, true))) return 1;
        wanted = L"maximus (Maximus 3D)";
    } else if (wanted == L"off") {
        if (!spatial.available) return SpatialError(out, kSpatialCallFailed);
        if (endpoint.hasMaximusPath() && ReportSettings(out, SetSpatialEnabled(endpoint.guid, false))) return 1;
        if (!spatial.defaultFormat.empty()) {
            const int status = SetSpatialFormatBlocking(endpoint.id, kSpatialOff);
            if (status != 0) return SpatialError(out, status);
        }
    } else {
        const SpatialFormat* known = FindKnownFormat(wanted);
        const std::wstring subtype = known ? known->subtype : NormalizeGuid(wanted);
        if (subtype.empty()) {
            out.Line(TrFormat(L"Error: unknown spatial sound format: %ls", value.c_str()));
            PrintUsage(out);
            return 2;
        }
        if (!spatial.supported) {
            out.Line(Tr(L"Error: this output doesn't support Windows spatial sound."));
            return 1;
        }
        const bool wasSpatial = endpoint.hasMaximusPath() && IsSpatialEnabled(settings, endpoint.guid);
        if (wasSpatial && ReportSettings(out, SetSpatialEnabled(endpoint.guid, false))) return 1;
        const int status = SetSpatialFormatBlocking(endpoint.id, subtype);
        if (status != 0) {
            if (wasSpatial) SetSpatialEnabled(endpoint.guid, true);
            return SpatialError(out, status);
        }
        wanted = known ? known->key : subtype;
    }
    out.Line(TrFormat(L"Spatial sound for %ls: %ls", endpoint.name.c_str(), wanted.c_str()));
    return 0;
}

// Switches the Maximus effects of an output on or off. Needs the Maximus pack (compatibility APO path) on the output.
int ApplyEffects(Output& out, const Endpoint& endpoint, bool enabled) {
    if (!endpoint.hasMaximusPath()) {
        out.Line(TrFormat(L"Error: Maximus Audio isn't set up on %ls (choose \"Maximus Audio\" in its audio enhancements).",
                          endpoint.name.c_str()));
        return 1;
    }
    if (ReportSettings(out, SetMaximusEnabled(endpoint.guid, enabled))) return 1;
    out.Line(enabled ? TrFormat(L"Maximus effects for %ls: on", endpoint.name.c_str())
                     : TrFormat(L"Maximus effects for %ls: off", endpoint.name.c_str()));
    return 0;
}

void Detail(Output& out, const std::wstring& text) { out.Line(L"    " + text); }

// Output of --status: global settings, whether the tray runs, then each active output and microphone with its
// state (compatibility APO, enhancement pack, Windows spatial formats, Maximus switches).
void PrintStatus(Output& out, const std::vector<Endpoint>& endpoints) {
    Settings settings;
    const LSTATUS status = ReadSettings(settings);
    out.Line(L"Maximus Audio");
    out.Line(status == ERROR_SUCCESS          ? Tr(L"Settings: HKLM\\SOFTWARE\\MaximusAudio (ok)")
             : status == ERROR_FILE_NOT_FOUND ? Tr(L"Settings: HKLM\\SOFTWARE\\MaximusAudio (missing)")
                                              : Tr(L"Settings: HKLM\\SOFTWARE\\MaximusAudio (inaccessible)"));
    out.Line(TrFormat(L"Mode: %ls; profile: %ls", OutputModeKey(settings.outputMode), ProfileKey(settings.profile)));
    out.Line(FindWindowW(kWindowClass, nullptr) ? Tr(L"Notification icon: running") : Tr(L"Notification icon: stopped"));
    if (endpoints.empty()) out.Line(Tr(L"No active audio output."));
    for (const Endpoint& endpoint : endpoints) {
        const SpatialInfo spatial = QuerySpatial(endpoint.id);
        out.Line(endpoint.isDefault
                     ? L"* " + TrFormat(L"%ls  %ls  (default output)", endpoint.name.c_str(), endpoint.guid.c_str())
                     : L"  " + endpoint.name + L"  " + endpoint.guid);
        Detail(out, endpoint.instanceId.empty() ? std::wstring(Tr(L"PnP instance: not verified"))
                                                : TrFormat(L"PnP instance: %ls", endpoint.instanceId.c_str()));
        Detail(out, endpoint.maximusInstalled ? Tr(L"Compatibility APO: attached") : Tr(L"Compatibility APO: not attached"));
        Detail(out, TrFormat(L"Maximus pack (Windows enhancements): %ls", PackDescription(endpoint.pack).c_str()));
        if (endpoint.sysFxDisabled) Detail(out, Tr(L"Audio enhancements are off for this output."));
        if (!spatial.available) {
            Detail(out, Tr(L"Windows spatial sound: status unavailable"));
            continue;
        }
        std::wstring formats;
        for (const SpatialFormat& format : spatial.formats) formats += (formats.empty() ? L"" : L", ") + std::wstring(format.key);
        const SpatialFormat* current = FindKnownFormat(spatial.defaultFormat);
        const std::wstring active =
            spatial.defaultFormat.empty() ? std::wstring(L"off") : current ? current->key : spatial.defaultFormat;
        Detail(out, formats.empty() ? TrFormat(L"Windows spatial sound: %ls (available: none)", active.c_str())
                                    : TrFormat(L"Windows spatial sound: %ls (available: %ls)", active.c_str(), formats.c_str()));
        Detail(out, TrFormat(L"Configured spatial sound: %ls", SelectionKey(CurrentSelection(endpoint, settings, spatial)).c_str()));
        if (endpoint.hasMaximusPath()) {
            // The state table is indexed by [effects on][Maximus 3D allowed].
            static constexpr const wchar_t* kStates[2][2] = {
                {TrNoop(L"Maximus effects: off; Maximus 3D: off"), TrNoop(L"Maximus effects: off; Maximus 3D: allowed")},
                {TrNoop(L"Maximus effects: on; Maximus 3D: off"), TrNoop(L"Maximus effects: on; Maximus 3D: allowed")}};
            Detail(out, Tr(kStates[IsMaximusEnabled(settings, endpoint.guid)][IsSpatialEnabled(settings, endpoint.guid)]));
        }
    }
    for (const Endpoint& mic : EnumerateInputs()) {
        out.Line((mic.isDefault ? L"* " : L"  ") + TrFormat(L"Mic: %ls  %ls", mic.name.c_str(), mic.guid.c_str()));
        Detail(out, mic.maximusInstalled ? Tr(L"Compatibility APO: attached") : Tr(L"Compatibility APO: not attached"));
        Detail(out, TrFormat(L"Maximus pack (Windows enhancements): %ls", PackDescription(mic.pack).c_str()));
        if (mic.sysFxDisabled) Detail(out, Tr(L"Audio enhancements are off for this mic."));
    }
}

// Asks the running tray to close with WM_CLOSE and waits up to 5 seconds for its process to end.
int QuitTray(Output& out) {
    HWND window = FindWindowW(kWindowClass, nullptr);
    if (!window) {
        out.Line(Tr(L"The notification icon isn't running."));
        return 0;
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, processId);
    const BOOL posted = PostMessageW(window, WM_CLOSE, 0, 0);
    const DWORD wait = process && posted ? WaitForSingleObject(process, 5000) : WAIT_FAILED;
    if (process) CloseHandle(process);
    if (wait == WAIT_OBJECT_0) {
        out.Line(Tr(L"Notification icon closed."));
        return 0;
    }
    out.Line(Tr(L"Error: the notification icon didn't close."));
    return 1;
}

// Runs the requested changes in a fixed order: default output, mode, profile, then spatial sound and effects of the
// (new) default output. Returns at the first failure, with the exit code of that step.
int Execute(Output& out, const Options& options) {
    bool changed = false;
    std::vector<Endpoint> endpoints = EnumerateEndpoints();
    if (!options.output.empty()) {
        // A packaged (Store) build does not change the default device itself: the user is sent to Windows sound settings.
        if (RunningPackaged()) {
            out.Line(Tr(L"Choose the default device in Windows sound settings."));
            return 1;
        }
        const Endpoint* endpoint = FindEndpoint(endpoints, options.output);
        if (!endpoint) {
            out.Line(TrFormat(L"Error: audio output not found: %ls", options.output.c_str()));
            for (const Endpoint& item : endpoints) out.Line(L"  " + item.name + L"  " + item.guid);
            return 1;
        }
        const HRESULT hr = SetDefaultOutput(endpoint->id);
        if (FAILED(hr)) {
            out.Line(TrFormat(L"Error: couldn't set the default output (0x%08lX).", static_cast<unsigned long>(hr)));
            return 1;
        }
        out.Line(TrFormat(L"Default output set to %ls", endpoint->name.c_str()));
        changed = true;
        endpoints = EnumerateEndpoints();
    }
    if (options.mode) {
        const LSTATUS status = WriteOutputMode(*options.mode);
        if (status != ERROR_SUCCESS) {
            out.Line(SettingsError(status));
            return 1;
        }
        out.Line(TrFormat(L"Mode: %ls", OutputModeKey(*options.mode)));
        changed = true;
    }
    if (options.profile) {
        const LSTATUS status = WriteProfile(*options.profile);
        if (status != ERROR_SUCCESS) {
            out.Line(SettingsError(status));
            return 1;
        }
        out.Line(TrFormat(L"Profile: %ls", ProfileKey(*options.profile)));
        changed = true;
    }
    int result = 0;
    if (!options.spatial.empty() || options.effects) {
        const Endpoint* endpoint = FindDefaultEndpoint(endpoints);
        if (!endpoint) {
            out.Line(Tr(L"Error: no default audio output."));
            return 1;
        }
        // --effects runs after --spatial: an explicit effects choice overrides "maximus", which turns them on.
        if (!options.spatial.empty()) result = ApplySpatial(out, *endpoint, options.spatial);
        if (result == 0 && options.effects) result = ApplyEffects(out, *endpoint, *options.effects);
        changed = changed || result == 0;
    }
    if (changed) {
        if (HWND window = FindWindowW(kWindowClass, nullptr)) PostMessageW(window, WM_APP_REFRESH, 0, 0);
    }
    if (options.status && result == 0) PrintStatus(out, EnumerateEndpoints());
    return result;
}

} // namespace

// Entry point of the command line mode; argv excludes the program name. Returns the exit code: 0 success, 1 failure,
// 2 usage error, 3 (--quality only) a higher format than the current one was detected.
int RunCli(int argc, wchar_t** argv) {
    Output out;
    // --quality is separate from the rest: it needs no settings and no other option, only COM for the format probe.
    if (argc == 2 && ToLower(argv[0]) == L"--quality") {
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) { out.Line(Tr(L"Error: COM unavailable.")); return 1; }
        const auto quality = InspectQuality(argv[1]);
        out.Line(QualityText(quality));
        CoUninitialize();
        return quality.probe != S_OK ? 1 : quality.higher() ? 3 : 0;
    }
    Options options;
    for (int index = 0; index < argc; ++index) {
        const std::wstring arg = ToLower(argv[index]);
        const bool hasValue = index + 1 < argc;
        if (arg == L"--status") {
            options.status = true;
        } else if (arg == L"--quit") {
            options.quit = true;
        } else if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
            options.help = true;
        } else if (arg == L"--spatial" && hasValue) {
            options.spatial = argv[++index];
        } else if (arg == L"--effects" && hasValue) {
            const std::wstring value = ToLower(argv[++index]);
            if (value == L"on" || value == L"1" || value == L"true") options.effects = true;
            else if (value == L"off" || value == L"0" || value == L"false") options.effects = false;
            else {
                out.Line(TrFormat(L"Error: --effects expects on or off: %ls", argv[index]));
                return 2;
            }
        } else if (arg == L"--output" && hasValue) {
            options.output = argv[++index];
        } else if (arg == L"--mode" && hasValue) {
            DWORD mode = 0;
            if (!ParseOutputMode(argv[++index], mode)) {
                out.Line(TrFormat(L"Error: unknown mode: %ls", argv[index]));
                return 2;
            }
            options.mode = mode;
        } else if (arg == L"--profile" && hasValue) {
            options.profile = ParseChoice(argv[++index], kProfileCount, ProfileKey, {});
            if (!options.profile) {
                out.Line(TrFormat(L"Error: unknown profile: %ls", argv[index]));
                return 2;
            }
        } else {
            out.Line(TrFormat(L"Error: unknown or incomplete argument: %ls", argv[index]));
            PrintUsage(out);
            return 2;
        }
    }
    if (options.help) {
        PrintUsage(out);
        return 0;
    }
    if (options.quit) return QuitTray(out);

    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
        out.Line(Tr(L"Error: COM unavailable."));
        return 1;
    }
    const int result = Execute(out, options);
    ShutdownWinRt();
    CoUninitialize();
    return result;
}

} // namespace maximus_studio
