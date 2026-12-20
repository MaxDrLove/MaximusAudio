# Contributing to Maximus Audio

This guide is for people who build, test or modify Maximus Audio. The user guide is the [README.md](./README.md); the design of the engine, the APO and the studio is described in [docs/Architecture.txt](./docs/Architecture.txt).

## Prerequisites

- Windows x64.
- Visual Studio with x64 C++ tools and Windows SDK 10.0.26100 or later. The reference build uses VS 2022. Select the matching `vs2019` (16.11, v142), `vs2022` or `vs2026` preset for separate caches. VS 2026 needs CMake 4.2+. Import `.vsconfig` where supported; install the SDK separately if the older installer does not list it. Preset availability is not a successful build on that toolset.
- CMake 3.20 or later (3.21 for the presets).
- Windows PowerShell 5.1 (`powershell.exe`): signing, icon checks, the manager and the simulated installation test.
- The WDK needed for the effect pack (InfVerif, Inf2Cat) is downloaded and verified by `BuildEffectPack` into the cache; no manual installation.

## Building and testing

The manager is the reference entry point:

```powershell
.\scripts\MaximusAudio.ps1 Release          # Build + Test + Package -> dist\Installation
.\scripts\MaximusAudio.ps1 Build            # Release build in build\cache
.\scripts\MaximusAudio.ps1 Test             # LifecycleTest.ps1 then CTest
.\scripts\MaximusAudio.ps1 BuildEffectPack  # Release + effect pack -> dist\EffectPack
.\scripts\MaximusAudio.ps1 StorePackage     # Build + tests + MSIX only -> dist\Store
.\scripts\MaximusAudio.ps1 Cleanup          # Preview only; -ApplyCleanup is required to remove stale staging files
```

The CMake presets use **the same cache** (`build\cache`) and the same options, so you can work from an IDE or from the command line:

```powershell
cmake --preset release
cmake --build --preset release
ctest --preset release
```

The `unsigned` preset builds into `build\unsigned` with `MAXIMUS_SIGN=OFF`: no certificate is created and the binaries are not signed. It suits development and a future continuous integration, not distribution (Windows may refuse an unsigned APO). The `dist` deliverables are produced by the manager.

None of these commands modifies Windows. Only the manager's `Install`, `InstallEffectPack` and `Uninstall` do. Exception: with `MAXIMUS_SIGN=ON` and without `MAXIMUS_SIGN_CERT_THUMBPRINT`, the first signing creates a local self-signed certificate in `Cert:\CurrentUser\My`, without adding it to the trusted authorities.

### Tests

| Test | Covers |
|---|---|
| `tests\LifecycleTest.ps1` | **Simulated** installation, conflicts, journal and restore; safe cleanup preview and removal of stale allowlisted staging files; search for the installation components (package, effect pack, consistency with `CMakeLists.txt`), elevation and missing WMI (run by `Test`, outside CTest). |
| `maximus_engine_dsp` | DSP engine: nominal operation, NaN/Inf watchdog, spatial rendering, preamp and tubes, equalizer, effects, limiter (including inter-sample peaks), multichannel. |
| `maximus_studio_compositions` | Studio, offline and on a redirected registry: window frame and pages, profiles and compositions (including the reported failure of the copy into the "Default" profile), the Maximus button, hiding in the tray, Settings (a saved language reaches the tray), and the Player: search, Network (UPnP and Windows shares on a fake server), This computer (prepared folders injected with `local::SetPlacesForTest`), TV lists (Free-TV, fake transport), the tag editor (its windows driven on a real WAV file: every kind of change saved by the tag engine, closing, read-only file, unreadable files and the right-click menu of the Player), radio titles and lyrics. |
| `maximus_studio_mixer` | Mixer on private playback sessions (skipped, code 77, when there is no audio output). |
| `maximus_studio_language` | Checks every catalog `locales\<tag>.po` (header, duplicates, placeholders, ASCII installer texts, share of translated texts, match with the catalogs embedded in the executable), that `fr.po` translates every text passed to `Tr`, `TrFormat`, `TrNoop` in `src\studio`, every dialog text of the `.rc`, every installer message, and the INF `[Strings]` sections, and the choice of the catalog for a Windows language tag (including the Chinese scripts and regions). |
| `maximus_studio_analysis` | Capture and analysis without a sound card: decoding of sample formats, levels per equalizer band and visualizer spectrum on synthetic signals. |
| `maximus_studio_media` | Player and karaoke, offline: JSON, LRC lyrics, playlists, links, radio directory, subtitles, track metadata, online services and loopback casting. |
| `maximus_studio_download` | Byte-identical loopback downloads, rejection of HTML, cancellation, no overwrite, real conversion to MP3, M4A, FLAC, WAV, WMA and MP4. |
| `maximus_studio_tags` | TagLib metadata, extended fields and cover art on generated media. |
| `maximus_studio_proxy`, `maximus_studio_proxy_dialog` | Optional classic proxy pool, relay and consent dialog. |
| `maximus_studio_gallery` | Layout of the eight pages, the window frame and Settings at six window sizes: no clipped, overlapping or out-of-view control, identical page rectangle and margins, a page that fills the page area. `maximus_studio_test --gallery <dir> [--shots] [tags\|all]` also writes a log and PNG captures per language. |
| `maximus_studio_search` | Online search without an API key: YouTube, SoundCloud and Twitch result parsers on recorded responses, and the filling of the result list. |
| `maximus_studio_autoeq_catalog` | The 9,183 offline headphone presets: counts per brand, alternate measurements, search by Unicode text. |
| `maximus_studio_autoeq` | Auto EQ in depth: parsing of TXT/CSV measurements, file limits, optimizer matrices, filter models, round trips, presets and device names, multi-script search. |
| `maximus_studio_formats` | File formats, offline: subtitles and their encodings, playlists, links, the XML reader of UPnP devices, lyrics files and the extension list of the Player. |
| `maximus_studio_radio` | Radio update, offline: directory servers, tested streams, replaced and lost stations, duplicates, cancellation. |
| `maximus_studio_local` | The **This computer** source on prepared folders: file rules, skipped folders, order, junction loops, hidden entries, Unicode and emoji names, limits, progress, cancellation, long paths, then a real search of this computer (invariants only). |
| `maximus_studio_tagform` | The rules of the tag editor without a window: the eleven boxes, display and parsing of the values (separators, line breaks, duplicates, limits, no cut surrogate pair), collecting only what was edited, comparison of two states, other fields, pictures, sizes, then the chain with the real tag engine on a generated WAV file with a Unicode name (a save without a change leaves the file identical byte for byte). |
| `maximus_studio_room` | "My room" model (dimensions, materials, speaker and listener positions), its persistence and the room editor. |
| `maximus_studio_visualizer` | Visualizer pacing and cost: frame budget, adaptive quality and the audio-only (radio) display in place of the video. |
| `maximus_studio_fullscreen` | Pointer movement, idle timeout and exit from the full-screen visualizer, video panel and detached window. |
| `maximus_apo_com_aggregation` | `MaximusAPO.dll` created by COM aggregation as in `audiodg.exe`. |

Any UI text added in English with `Tr(L"...")`, `TrFormat` or `TrNoop` (and any installer message written `Get-Text 'English text'`) must get its French translation in `locales\fr.po`, the reference catalog, otherwise `maximus_studio_language` fails. The other catalogs may lag behind: a text without a translation is shown in English, and the test only requires that at least half of the texts are translated. To support another language, add one `locales\<tag>.po` (copy `fr.po`, translate the `msgstr` values, set the `Language` and `Language-Name` headers): no code change is needed, and the language appears in Settings. At most 62 catalogs are accepted (the language list holds 64 entries with Automatic and English). The installer texts of Latin-script catalogs stay ASCII; a catalog may leave them untranslated.

The studio tests that open windows (the default `maximus_studio_test` run, which is `maximus_studio_compositions`, and `maximus_studio_gallery`) redirect `HKLM` and `HKCU` to a private registry root (`tests\IsolatedRun.h`, `tests\PrivateRegistry.h`): a scratch subtree `HKCU\Software\MaximusAudioTest-<pid>`, deleted at the end, or an application hive file in the temp folder when `HKCU` is read-only. They never read or write the real audio settings.

## Source layout

| Folder | Content | CMake target |
|---|---|---|
| `include` | Public C API of the engine (`MaximusAudio.h`) and shared equalizer settings. | — |
| `src\engine` | Real-time C++20 DSP engine: rendering, preamp, effects, equalizer, limiter. | `maximus_engine` (static) |
| `src\apo` | COM system effect loaded by `audiodg.exe`. | `maximus_apo` → `MaximusAPO.dll` |
| `src\studio` | Win32 studio and notification icon. `Main.cpp`, `TrayIcon.cpp`, `TrayPromotion.cpp` and `CommandLine.cpp` make up the executable; the rest is a tested library. | `maximus_studio_core`, `maximus_studio` → `MaximusAudio.exe` |
| `src\shared` | Headers shared by the studio and the APO (settings, pack identifiers). | — |
| `resources` | `.rc`, `resource.h`, icon and its SVG artwork, manifest, version template. | — |
| `driver` | `MaximusAudioEffects.inx`, the single source of the two INF files of the Windows effect pack. | `maximus_effect_pack` |
| `locales` | Translation catalogs `<tag>.po` (English text → translation), embedded in `MaximusAudio.exe` and installed next to the manager. | — |
| `scripts` | Manager `MaximusAudio.ps1` and the scripts called by CMake. | — |
| `tests` | C++ tests (CTest) and the simulated PowerShell test. | `maximus_*_test` |
| `packaging\store` | MSIX template, localized texts and submission folder. | — |
| `docs` | Architecture, audit and publication TODO. | — |

Generated folders, never edited by hand nor shipped with the sources:

- `build`: CMake caches (`build\cache` for the manager and the `release` preset), including `generated\MaximusVersion.h` and the stamped INF files of `driver`.
- `dist`: the `Installation`, `EffectPack` and `Store` deliverables.

## Naming conventions

- **CMake targets**: `maximus_<component>`; the produced files keep their public name thanks to `OUTPUT_NAME` (`MaximusAudio.exe`, `MaximusAPO.dll`). CTest tests: `maximus_<component>_<subject>`.
- **C++ namespaces**: `maximus_studio` (studio), `maximus_studio::pages` (studio pages), `maximus_studio::audio` (capture and analysis of the played sound), `maximus_dsp` (engine), `maximus_settings` (shared settings), `maximus_pack` (pack identifiers); the public C API is prefixed `maximus_` / `Maximus`.
- **Studio files**: named after their role (`StudioWindow`, `AudioDevices`, `DevicesPage`, `Mixer`, `Settings`, `I18n`, `Visualizer`, `LoopbackCapture`, `SpectrumAnalysis`, `SpatialSound`...). Each page of the window has its own file `<Page>Page.cpp` (`EqualizerPage`, `SpatialPage`, `EffectsPage`, `VisualizerPage`); what they share with `StudioWindow.cpp` is declared in `StudioPages.h`, and their private helpers stay in an anonymous namespace. The `Tray` prefix is reserved for the notification icon (`TrayIcon`, `TrayPromotion`). Shared pieces have their own files: `StudioLayout.h` (resizable page layout), `RoomEditor` (the My room control), `LyricsLook` and `LyricsPainter` (karaoke themes and animations), `IcyMetadata`, `NetworkMedia`, `LocalMedia` and `IptvLists` (radio titles, UPnP and Windows shares, the music and videos of the local disks, Free-TV lists).
- **Runtime identifiers not to rename**: window class `MaximusAudio.Tray` and mutex `Local\MaximusAudio.Tray` (single instance, including against an already installed version), MSIX startup task `MaximusAudioTray`, CLSIDs and GUIDs of the APOs and the pack, keys `HKLM\SOFTWARE\MaximusAudio` and `HKCU\Software\MaximusAudio`. Changing them would break compatibility with existing installations.

## Version and release

Set the product, MSIX and driver version at the top of [CMakeLists.txt](./CMakeLists.txt); it is the only place where a version number is written. The revision (last component) must stay zero, because the Store reserves it:

```cmake
project(MaximusAudio VERSION 1.0.0.0 ...)
set(MAXIMUS_RELEASE_DATE "12/19/2026")   # MM/DD/YYYY, DriverVer date of the INF files
```

CMake carries it into:

- `MaximusVersion.h`, generated from `resources\MaximusVersion.h.in`: FileVersion and ProductVersion of `MaximusAudio.exe`, ProductVersion of `MaximusAPO.dll`. The APO's FileVersion stays 1.0.0.0, the version of its COM interface;
- the `DriverVer` line of the two INF files, rewritten in `build\cache\driver` as `stampinf` would. The `DriverVer` in `driver\MaximusAudioEffects.inx` is only a placeholder that the build replaces;
- the MSIX version, read from `CMakeLists.txt` by `StorePackage`.

Before a release:

1. Bump `VERSION` and `MAXIMUS_RELEASE_DATE`.
2. In [CHANGELOG.md](./CHANGELOG.md), rename "Unreleased" to the dated version number.
3. Run `Release`, `BuildEffectPack` and then `StorePackage`; check the signatures (`Get-AuthenticodeSignature`), the version of `dist\Installation\MaximusAudio.exe` and the sums in `dist\SHA256SUMS.txt` (command in the [README](./README.md)), to be published with the deliverables.
4. Follow [docs/Audit-and-Publication-TODO.md](./docs/Audit-and-Publication-TODO.md) for the remaining requirements (production signing, CAPX, hardware acceptance testing).

## File conventions

[.editorconfig](./.editorconfig) sets the indentation (4 spaces; 2 for JSON and XML outside `.vscode`), the final newline and the removal of trailing whitespace. Additional rules:

- **PowerShell**: ASCII only, no BOM, CRLF line endings. Windows PowerShell 5.1 reads scripts without a BOM as ANSI. The manager and build tools share `UiLanguage.ps1`; CMake embeds it and `WindowsAudio.ps1` in the shipped manager before signing it. Messages are English `Get-Text 'English text'` keys; their translations live in the catalogs, and `fr.po` keeps PowerShell texts ASCII (no accents), because the Windows PowerShell 5.1 console may not display accented characters correctly.
- **C++**: C++20; the engine and the studio build with `/W4`, and the full build must stay warning-free. In `maximus_process_*` and `APOProcess`, no allocation or waiting: the APO reads its published parameters without a lock.
- **Resources**: `MaximusAudio.rc` is UTF-8 (`#pragma code_page(65001)`) and its dialogs are in English, translated at run time.
- **Icon**: edit `resources\MaximusAudio.svg`, then regenerate `resources\MaximusAudio.ico` with `scripts\New-MaximusAudioIcon.ps1`. The Store logos are generated by `StorePackage`.
- **INF**: CRLF; every string added to `[Strings]` must also appear in `[Strings.000c]`.
