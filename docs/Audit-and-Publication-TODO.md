# Maximus Audio: audit and publication TODO

Date: December 3, 2026. Version examined: internal prototype 4.0.0.0 (renumbered 1.0.0.0 for the first public release), Windows x64.

Update after the audit: inter-sample limiter fixed (P1-07), then restructuring without a Git repository (directory layout `src\engine`, `src\studio`, `src\shared`, `resources`; `maximus_*` targets; single version in `CMakeLists.txt`; deliverables in `dist`). The links below follow the new names; the commands and outputs in Appendix A remain those of the original audit. Later work (English sources with `locales\*.po` catalogs, rename to Maximus Audio, output modes and room editor, hide to tray, new visualizer styles, Free-TV lists and network sources) changed the code after the audit: the file and line citations were re-checked against the current sources, but the findings themselves were not re-run. See [CHANGELOG.md](../CHANGELOG.md) and [CONTRIBUTING.md](../CONTRIBUTING.md).

## Verdict

**Solid technical foundation, suitable for continuing a supervised beta; general-public release and Microsoft Store compliance are not yet achieved.**

The project is not a mere mock-up: the DSP engine, COM APO, interface, transactional installation, translations and tests are already in place. The main remaining work concerns Windows certification, distribution, evidence on real hardware and operational quality, rather than adding effects.

This audit distinguishes:

- **Observed**: build, tests, signatures, MSIX contents and INF validation run locally.
- **Documentation/architecture gap**: comparison of the code with the published requirements.
- **To validate**: behavior that requires an acceptance-test machine, an external certification or tests not yet performed.

It is neither a Microsoft certification, nor an exhaustive security audit, nor legal advice on GDPR/Quebec Law 25. Legal obligations depend in particular on the territories of distribution and on the publisher's identity.

## 1. Checks actually performed

### Normal configuration, before any variant

1. Run of the manager's `Test` action on the existing cache: simulated PowerShell tests passed and **5/5 CTest tests passed**, none skipped.
2. Run of `Build`: Release x64, APO and signing enabled according to the manager.
3. New run of `Test`: **5/5 passed**, then direct run of the DSP test bench.
4. Inspection of the signatures and reading of the MSIX without installing it.
5. InfVerif `/w` on both INF files: **exit code 0**.
6. SignTool `/pa /c` verification: the DLL and both INF files are present in the signed catalog.
7. Identical hashes between the DLL in the cache, the one in the Installation package and the one in the effect pack; the cache and Installation executables are also identical.

### Separate verification variant

Full build in a **fresh cache**, with `MAXIMUS_BUILD_APO=ON`, `BUILD_TESTING=ON`, **`MAXIMUS_SIGN=OFF`**, without modifying the usual cache: success, then **5/5 CTest passed**. No compiler warning visible in this output.

This variant verifies the rebuild from the available sources, not bit-for-bit binary reproducibility nor a build on a clean machine. Tools observed: MSVC 19.44.35230.0, SDK 10.0.26100.0; local Windows target reported by CMake: 10.0.29712. This is not a validation of the minimum Windows versions advertised.

### Limits of the intervention

- No driver installed/uninstalled, no audio service restarted, no trusted root added by the audit.
- No change to the output, the microphone or the Windows format; no microphone recording.
- The Studio/COM tests redirect their registry keys to test keys; the mixer test uses private, non-persistent sessions.
- The "installed" messages of the PowerShell test are **simulations**, not a real installation.
- No WACK/HLK run, no Partner Center submission, no test of the installed MSIX and no new build of the Store package.
- No acoustic test and no evidence of the DSP running in a real `audiodg.exe` stream.
- No functional code modified; only this report is added to the sources. The audit's temporary build files are deleted after verification.

## 2. Strengths to keep

| Area | Verified items |
|---|---|
| Architecture | Static C++20 core, separate COM APO wrapper, distinct Win32 interface; see [CMakeLists.txt](../CMakeLists.txt). |
| Real time | Main allocations in `LockForProcess`, atomic read of the settings in the callback, separate capture/playback processing; [MaximusAPO.cpp](../src/apo/MaximusAPO.cpp), lines 706, 817 and 929. This does not replace a full audit of the real-time constraints. |
| DSP | Measured tests: spatialization, 8/16/24/32-band EQ, preamps, effects, multichannel isolation, NaN/Inf and sample limiter; [EngineTest.cpp](../tests/EngineTest.cpp). |
| COM | Aggregated/non-aggregated creation, lifetime, configuration and activation of the pack classes tested; [MaximusAPOComTest.cpp](../tests/MaximusAPOComTest.cpp), lines 810 and 840. |
| Settings | Composition written through a KTM transaction, migrations of the old formats; [Settings.cpp](../src/studio/Settings.cpp), lines 249 and 269. |
| Installation | Journal, hash checks, protection of third-party effects, simulated restore after a failure; [MaximusAudio.ps1](../scripts/MaximusAudio.ps1), line 641, and [LifecycleTest.ps1](../tests/LifecycleTest.ps1). |
| Interface | English/French, keyboard navigation, high-contrast support and PerMonitorV2 manifest. Screen reader compliance remains to be demonstrated. |
| Distribution | MSIX containing the studio without the APO DLL; real studio/pack separation. Pack catalog consistent with its three verified files. |
| Documentation | Explicit distinction between "configured effect" and "DSP actually traversed", HRTF and True Peak limits already documented; [README.md](../README.md), lines 22 and 101, and [Architecture.txt](Architecture.txt), lines 27 and 466. |

## 3. Compliance and priority obstacles

### A. Windows 11 APO / CAPX: major architectural gap

**Finding:** `CMaximusAPO` derives from `IAudioSystemEffects2`, not from `IAudioSystemEffects3` ([MaximusAPO.h](../src/apo/MaximusAPO.h), line 49). The settings come from HKLM, watched by `RegNotifyChangeKeyValue` and a thread created by `CreateThread` ([MaximusAPO.cpp](../src/apo/MaximusAPO.cpp), lines 308 and 364). The absence of the third interface is deliberately explained in [Architecture.txt](Architecture.txt), line 637.

**Requirement:** Microsoft states that new APOs shipped on a Windows 11 device must satisfy CAPX and be validated by HLK; the documentation specifically gives storing settings directly in the registry instead of using the Settings Framework as an example of failing the associated test [S2].

**Conclusion:** the certifiable Windows 11 path requires a CAPX study/migration, not just a signature. The current architecture must not be presented as WHCP compliant. HLK was not run: this is a gap against the published requirements, not an observed HLK result. Confirm with Microsoft the exact applicability to the chosen distribution channel.

### B. Microsoft Store: driver dependency to be accepted

The MSIX/driver separation is correct, but **it does not guarantee admission to the Store**. Policy 10.2.4 [S1] provides for case-by-case review of dependencies on WHCP-certified third-party drivers and for their declaration in the certification notes. It also asks for an essential dependency to be announced **at the beginning** of the description.

The dependency used to be stated after the feature lists. The English and French descriptions now open with an **Important** paragraph that states it ([Store-Listing.md](../packaging/store/Store-Listing.md), lines 19 and 121), and the system requirements repeat it (lines 86 and 184). The equalizer and the effects, however, still occupy the first commercial positions of the short description and of the product features.

**Action:** choose between a standalone studio sold for its features without the APO, or a companion to a certified pack, possibly following the HSA model recommended by Microsoft [S3]. Do not build a driver acquisition flow from the Store app without also checking policy 10.1.5.

### C. Undocumented Windows API

`IPolicyConfig::SetDefaultEndpoint(PCWSTR deviceId, ERole role)` is declared locally and called by `SetDefaultRoles(const std::wstring&)` for the three Windows roles. The output and microphone paths both end up there ([AudioDevices.cpp](../src/studio/AudioDevices.cpp), lines 24, 382, 391 and 393).

Policy 10.2.8 requires supported methods for changing Windows preferences [S1]. The risk is already acknowledged in [Certification.md](../packaging/store/Certification.md), line 57.

**Recommended action for the Store:** replace these direct changes with opening Windows Settings, or obtain explicit confirmation of a supported method before submission. Also audit the reading of binary spatial descriptors at fixed offsets ([AudioDevices.cpp](../src/studio/AudioDevices.cpp), line 45). No malfunction of this API was provoked during the audit.

### D. Development signing, not a production chain

The five artifacts examined are `Valid` **on this PC**, but all carry `CN=Maximus Audio (signature locale)`, are self-signed and have no timestamp.

Two distinct cases:

- **MSIX sent to the Store:** the Store signs the package; a purchased public certificate is not required for this submission alone [S4]. The correct Partner Center identity is nevertheless needed.
- **Direct distribution and effect pack:** define a production chain of trust and the driver certification/signing path. Do not ask the general public to trust a self-signed root.

Important linked point: `Install-PnpPack` requires the CAT signer to be exactly the signer of the installed DLL ([WindowsAudio.ps1](../scripts/WindowsAudio.ps1), line 201). This check suits the current local package, but must be reviewed/tested for a catalog signed by Microsoft and a DLL signed by the publisher. Do not simply remove the validation: verify the chain and the membership of the files in the catalog.

### E. Unfinished Store submission file and privacy policy

- [Store.json](../packaging/store/Store.json) still contains a local identity; the existing MSIX reuses this identity.
- [Privacy-Policy.md](../packaging/store/Privacy-Policy.md), lines 3 and 76: date and contact to be completed. No published policy URL is provided in the listing.
- The general statement "Maximus Audio does not read microphone audio" had to be limited to the **studio**: the pack does process microphone samples in `ProcessCapture` ([MaximusAPO.cpp](../src/apo/MaximusAPO.cpp), line 817). The privacy policy now makes this distinction ([Privacy-Policy.md](../packaging/store/Privacy-Policy.md), line 55); keep describing this local processing without confusing it with recording or transmission.
- The visualizer's loopback capture is local and tied to the active views in the paths examined ([Visualizer.cpp](../src/studio/Visualizer.cpp), lines 1911 and 1965; [LoopbackCapture.cpp](../src/studio/LoopbackCapture.cpp), line 121). The absence of network telemetry is consistent with the sources reviewed, but was not certified by a network capture.
- The listing announces Windows 11 build 22000 for the studio; the pack requires build 26100 ([Package.appxmanifest](../packaging/store/Package.appxmanifest), line 22, and [WindowsAudio.ps1](../scripts/WindowsAudio.ps1), line 182). Display both minimums explicitly.
- No project license file, license inventory/SBOM, CI workflow or WACK/HLK report was found in the folder provided. This does not prove their absence at the publisher. An open-source license is not mandatory: clarify the distribution rights and the notices according to the chosen model.

### F. Quality assurance: good foundation, insufficient field evidence

The DSP/COM tests examined mainly use **48 kHz** ([EngineTest.cpp](../tests/EngineTest.cpp), line 18; [MaximusAPOComTest.cpp](../tests/MaximusAPOComTest.cpp), line 141), whereas the playback path accepts 8 to 768 kHz. The 96/192 kHz format-selection tests are negotiation simulations, not a DSP validation at those sample rates.

CTest and InfVerif successes demonstrate neither actual loading in the Windows audio engine, nor compatibility with OEM drivers, nor the absence of long-duration dropouts. WACK is only offered as optional in [Certification.md](../packaging/store/Certification.md), line 33; make it an internal release gate.

### G. Limiter: fix for the measured inter-sample case

Additional offline test: mono, 48 kHz, 12 kHz sine at 45° phase, input amplitude 1, ceiling configured at -1 dB. After settling, the samples stay at -3.010 dBFS, but the reconstructed sine amplitude is approximately 0 dBFS, i.e. **1 dB above the ceiling named `true_peak_limit_db`**.

The old detector used:

```text
mid = (-y3 + 9*y2 + 9*y1 - y0) / 16
peak = max(abs(y1), abs(y2), abs(mid))
```

The fix replaces this detection with a 4x-oversampled FIR reconstruction filter, adds 17 frames of latency (65 in total at 48 kHz with the 1 ms look-ahead) and adds a regression test at the unfavorable phase, as well as several other frequencies/phases ([MaximusAudio.cpp](../src/engine/MaximusAudio.cpp), [EngineTest.cpp](../tests/EngineTest.cpp)). Oversampling remains a practical estimate and is not a certified True Peak measurement. Standardized validation and multi-frequency tests are still on the agenda.

**Important nuance:** [Architecture.txt](Architecture.txt), line 466, already acknowledges this approximation. This is not a new failure of the sample ceiling: it is a confirmed limit that must stay explicit in the commercial promises and the API, or be corrected if a dBTP guarantee is wanted. This analytical test is not a BS.1770 certification and does not measure any acoustic pressure.

### H. Usability, maintenance and persistence

- The custom EQ responds to the keyboard, but no explicit `WM_GETOBJECT`/UI Automation/MSAA implementation was found in the sources. Test Narrator/NVDA before concluding that the bands are accessible; [EqualizerControl.cpp](../src/studio/EqualizerControl.cpp), line 689. The room editor names its selection through the window name and an `EVENT_OBJECT_NAMECHANGE` notification ([RoomEditor.cpp](../src/studio/RoomEditor.cpp), line 183), still without a UI Automation provider.
- A new package version is refused until the old one has been uninstalled ([MaximusAudio.ps1](../scripts/MaximusAudio.ps1), line 649). This is documented, but an update/repair path with rollback is missing from the general-public experience.
- The machine settings are global and the Users group can write their values ([WindowsAudio.ps1](../scripts/WindowsAudio.ps1), line 488). Define the multi-user rules and per-endpoint settings with the future CAPX framework; this finding is not proof of exploitation.
- `ApplyComposition` returns the state of the HKLM transaction; the failure of `SyncDefaultComposition` reaches the caller only through the optional `defaultSaved` argument ([Settings.cpp](../src/studio/Settings.cpp), lines 269 and 292). The studio window reports it ("Settings applied, but the Default profile wasn't saved", `Activate` in [StudioWindow.cpp](../src/studio/StudioWindow.cpp)); the tray and the profile recall ignore it. A personal save failure is therefore a path to test and report separately; it was not reproduced here.
- Several WinRT errors are reduced to an unavailable or generic state ([SpatialSound.cpp](../src/studio/SpatialSound.cpp), lines 131 and 166). The APO already has ETW traces: complete the interface diagnostics, do not add remote telemetry by default.
- The catalog has **13 tube models + Clean**; the listing now says "13 tube models plus a clean no-tube mode" ([Store-Listing.md](../packaging/store/Store-Listing.md), line 22); [MaximusAudio.h](../include/MaximusAudio.h), lines 81 to 86. Wording harmonized.

## 4. Prioritized TODO with acceptance criteria

Dependencies are functional, not a calendar estimate. P0 blocks the channel concerned; P1 is the professional acceptance testing; P2 then improves the product.

### P0 - before a public release

- [ ] **P0-01 - Set the channel and the commercial scope.** Owner: product + technical lead.
  - Decide between a standalone studio, a Store/HSA companion + certified pack, and/or direct distribution.
  - Deliverable: table of the features available without the pack, with the pack and by Windows version.
  - Acceptance: essential dependency announced from the very start of the FR/EN listings; prior validation of the third-party driver path with Microsoft for the Store channel.

- [ ] **P0-02 - Define, then implement, the pack's CAPX compliance.** Depends on P0-01. Owner: Windows audio.
  - Address `IAudioSystemEffects3`, the Settings Framework and the relevant CAPX services for notification, logging and threading; do not add AEC without need.
  - Plan the migration of existing profiles and the separation of personal/machine/endpoint settings.
  - Acceptance: applicable HLK tests passed, report archived and studio behavior preserved. Without this, do not announce a WHCP-certified pack.

- [ ] **P0-03 - Remove unsupported Windows changes from the Store variant.** Depends on P0-01. Owner: Windows UI.
  - Replace `IPolicyConfig` with a Windows Settings flow and inventory the other undocumented interfaces/properties.
  - Acceptance: no default device change through a private API in this variant; user navigation tested on the supported versions.

- [ ] **P0-04 - Separate local signing from production publishing.** Depends on P0-01; pack finalization after P0-02. Owner: release.
  - Real Store identity; recognized signature and timestamp for direct distribution; appropriate Microsoft procedure for the pack.
  - Adapt the CAT/DLL validation without losing the integrity checks.
  - Acceptance: installation on a clean Windows without a development root, without disabling Secure Boot/audio protections; chain/catalog verification passed; production mode fails explicitly if the identity/signature is a test one.

- [ ] **P0-05 - Finish privacy, support and distribution rights.** Depends on the P0-01 scope. Owner: publisher.
  - Public privacy URL, date, identity/contact, distinction between studio and APO microphone processing, retention and deletion of profiles.
  - License/terms-of-use choice, provenance of sources and visuals, notices for redistributed components; inventory/SBOM suited to the deliverable.
  - Acceptance: no remaining "to be filled in", accessible links, accurate descriptions, documented rights. Have the territorial obligations validated if necessary.

- [ ] **P0-06 - Validate the final packages on a clean machine.** Depends on P0-02/03/04/05 according to the channel. Owner: QA.
  - WACK for the final MSIX, applicable HLK for the pack, standard and administrator installation/uninstallation.
  - Before: record endpoints, OEM effects, formats, trust and profiles. During: installation, then explicit selection of the pack and a measurable synthetic stream. After: removal, restore and absence of unexpected leftovers.
  - Acceptance: evidence of loading in `audiodg.exe` AND measurement of the processing; no unresolved critical result; Store/WHCP approval obtained before claiming it.

### P1 - professional quality and release acceptance testing

- [ ] **P1-01 - Version and automate the release gates.** Owner: release.
  - Controlled source repository, consistent EXE/product/INF versions, tags, history and exclusion of generated files.
  - Windows CI: fresh cache, PowerShell + CTest tests, InfVerif, MSIX validation, signature and catalog verification; pinned tools.
  - Acceptance: a release traceable to its sources, tests and tools, SHA-256 sums published; no package published after a failure. Keep an unsigned CI build separate from the signing job.
  - Progress: the sources are in a Git repository (`.gitignore` excludes `build`, `dist` and secrets); single version `project(VERSION)` + `MAXIMUS_RELEASE_DATE` carried into the EXE, the DLL, the MSIX and the `DriverVer` of the INF files; separate deliverables in `dist` with `SHA256SUMS.txt`; CMake presets `release` and `unsigned` (separate unsigned build). Remaining: remote repository, release tags, Windows CI and pinned tools.

- [ ] **P1-02 - Add the real audio matrix and the formats.** Depends on P0-02 for the target pack. Owner: audio QA.
  - Proposed minimum: 44.1/48/96/192 kHz; mono/stereo/5.1/7.1/7.1.4; USB headphones, built-in sound card, HDMI and Bluetooth; capture and playback.
  - Test the 8/768 kHz limits offline or explicitly reduce the advertised range; short/variable buffers, in-place processing, silence, invalid buffers, extreme parameters.
  - Test sleep/resume, disconnect/reconnect, output change, communications/RAW/exclusive modes and OEM effects.
  - Acceptance: dated matrix, expected results for each case, zero unresolved reproducible audio failures; limitations of the modes bypassing the APO documented.

- [ ] **P1-03 - Measure real-time performance.** Depends on P1-02. Owner: DSP.
  - Measure the maximum and the p99/p99.9 of the callback, allocations/locks/page faults, CPU, memory and energy; effects/EQ active, multiple instances and small block size.
  - Proposed internal targets, not Microsoft criteria: p99.9 < 50% of the block period on the minimum machine; no period overrun or dropout attributable to the APO for 8 h.
  - Acceptance: ETW reports and budgets per format; no continuous memory growth; explain any change to the supported scope.

- [ ] **P1-04 - Add update, repair and recovery.** Owner: installation.
  - Plan a signed general-public installation, understandable progress, UAC cancellation, resumption after interruption, profile migration, optional deletion of data.
  - Acceptance: N-1 → N scenarios, failure midway, rollback to N-1 and complete removal tested without loss of OEM effects or of retained profiles.
  - Do not add a complex auto-update to the Store studio: use the Store update for this component.

- [ ] **P1-05 - Validate accessibility and the first launch.** Owner: UI + QA.
  - Narrator/NVDA, EQ bands named with frequency/gain/range, keyboard only, visible focus, contrast and DPI 100/150/200%.
  - Explain the features inactive without the pack and the Windows steps; plan for animation reduction.
  - Acceptance: all essential actions usable without a mouse and their values accessible to the screen reader; FR/EN screenshots faithful to the deliverable.

- [ ] **P1-06 - Make diagnostics and saving reliable.** Owner: UI.
  - Keep context/HRESULT for errors; distinguish applied setting, saved profile, selected pack and DSP actually observed.
  - Test HKCU access denied, corrupted data, session concurrency and failure to synchronize the default profile.
  - Acceptance: no misleading save confirmation in these cases; diagnostics that can be exported voluntarily, without audio or unnecessary identifiers.

- [x] **P1-07 - Fix the measured inter-sample case of the limiter.** Owner: DSP + documentation.
  - The 4x FIR detector, the reported latency and the 12/18/20 kHz tests cover the reproduced defect.
  - Before any dBTP guarantee: validate an independent standardized method, intersample-overs sweep, impulses and multichannel. No promise of hearing protection without acoustic calibration.

### P2 - after the fundamentals are stabilized

- [ ] **P2-01 - Improve maintainability.** Extract only the responsibilities that have become hard to test from the large UI/visualizer files; keep the behavior tests.
  - Done: folders and targets per component, studio files named by role, `wWinMain` isolated in `Main.cpp`, `.editorconfig`, [CONTRIBUTING.md](../CONTRIBUTING.md). Remaining: split `StudioWindow.cpp` and `Visualizer.cpp`.
- [ ] **P2-02 - Improve the profiles.** Versioned export/import, backup chosen by the user, per-endpoint settings if consistent with the CAPX design.
- [ ] **P2-03 - Finalize the presentation.** Publish screenshots, changelog, troubleshooting guide, known limitations and support policy (the "13 tubes + Clean" wording is already harmonized).
  - Done: [CHANGELOG.md](../CHANGELOG.md) created ("Unreleased" section). What remains is the public content.
- [ ] **P2-04 - Run a hardware beta.** Structured feedback, documented regressions and stop criteria; no mandatory remote telemetry.

### Recommended order

1. Decide P0-01 before investing in a UI overhaul.
2. Handle CAPX, the Store API, signing and documents in parallel according to their dependencies.
3. Set up the CI early; then build the hardware acceptance tests and the installation paths.
4. Run WACK/HLK and the acceptance tests on the **final artifacts**, not on an old DLL.
5. Publish after closing the P0 items of the chosen channel and the relevant P1 criteria. ARM64, cloud and new effects are not needed for a first professional x64 release.

## 5. Official sources

Accessed on December 3, 2026.

- **[S1]** [Microsoft Store Policies 7.20](https://learn.microsoft.com/en-us/windows/apps/publish/store-policies), in effect on October 22, 2026: 10.1.1, 10.1.5, 10.2.4, 10.2.8, 10.5.1. Rule 10.2.9 on EXE/MSI installers must not be confused with MSIX submission.
- **[S2]** [Windows 11 APIs for Audio Processing Objects](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/windows-11-apis-for-audio-processing-objects), section "Windows 11 APO CAPX development requirements".
- **[S3]** [Audio Processing Object Architecture](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/audio-processing-object-architecture), HSA, SFX/MFX/EFX slots and APO tests.
- **[S4]** [Sign your MSIX package](https://learn.microsoft.com/en-us/windows/msix/package/sign-msix-package-guide), distinction between local tests, production and Store.
- **[S5]** [Implementing Audio Processing Objects](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/implementing-audio-processing-objects), non-blocking requirements and memory/code of the real-time path.
- **[S6]** [Windows App Certification Kit](https://learn.microsoft.com/en-us/windows/uwp/debug-test-perf/windows-app-certification-kit), local validation and its limits with respect to the Store decision.

## Appendix A - verification commands and outputs

The scripts below were run from the project root. The outputs quoted are exact lines, selected without rewriting. Source reading and symbol searches were carried out separately. The session paths are those of this run; the temporary caches are not files to be distributed. These commands reflect the layout at the time of the audit: the manager then located at the root is now `scripts\MaximusAudio.ps1` (for example `.\scripts\MaximusAudio.ps1 Test`).

### Local inventory

```powershell
$files = Get-ChildItem .\src,.\include,.\tests,.\driver,.\packaging,.\docs -Recurse -File; $files | Where-Object Extension -in '.cpp','.h','.ps1','.md','.txt','.inf','.cmake' | ForEach-Object { '{0,6} {1}' -f (Get-Content -LiteralPath $_.FullName).Count, $_.FullName.Substring((Get-Location).Path.Length + 1) }; Get-ChildItem -Force | Select-Object Mode,Name
```

### Initial tests

```powershell
& "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy RemoteSigned -File .\MaximusAudio.ps1 Test 2>&1 | Tee-Object -FilePath "$env:TEMP\audit-test-default.txt"; exit $LASTEXITCODE
```

```text
OK: selection, capture SFX, conflicts, journal, installed Applications entry and restore simulated.
100% tests passed out of 5
Total Test time (real) =   8.01 sec
```

### Usual build

```powershell
& "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy RemoteSigned -File .\MaximusAudio.ps1 Build 2>&1 | Tee-Object -FilePath "$env:TEMP\audit-build-default.txt"; exit $LASTEXITCODE
```

```text
-- Selecting Windows SDK version 10.0.26100.0 to target Windows 10.0.29712.
-- Configuring done (0.3s)
-- Generating done (0.5s)
-- Build files have been written to: <repository>/build/cache
```

### Tests after the build and existing DSP measurements

```powershell
& "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy RemoteSigned -File .\MaximusAudio.ps1 Test 2>&1 | Tee-Object -FilePath "$env:TEMP\audit-test-after-build.txt"; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }; & .\build\cache\Release\maximus_engine_test.exe 2>&1 | Tee-Object -FilePath "$env:TEMP\audit-engine-details.txt"; exit $LASTEXITCODE
```

```text
Test project <repository>/build/cache
    Start 1: maximus_engine_watchdog
1/5 Test #1: maximus_engine_watchdog ..........   Passed    2.04 sec
    Start 2: maximus_studio_compositions
2/5 Test #2: maximus_studio_compositions ......   Passed    2.39 sec
    Start 3: maximus_studio_mixer
3/5 Test #3: maximus_studio_mixer .............   Passed    0.84 sec
    Start 4: maximus_studio_language
4/5 Test #4: maximus_studio_language ..........   Passed    0.18 sec
    Start 5: maximus_apo_com_aggregation
5/5 Test #5: maximus_apo_com_aggregation ......   Passed    2.19 sec

100% tests passed out of 5

Total Test time (real) =   7.66 sec
```

```text
[OK Nominal] Blocks=80 | Width=0.938 | Ext=0.697 | Dlg=1.000 | f_lock=80.0 Hz | CB=93.5 us | Watchdog=0
[OK Stress NaN/Inf] Watchdog=1 | SafeBlend=1.000
[OK Limiter Speakers] peak=0.8913 (ceiling 0.8913)
[OK Limiter Transaural] peak=0.8913 (ceiling 0.8913)
```

The callback time above is that of a single observed block, not a percentile or a performance guarantee.

### Signatures and MSIX contents

```powershell
$paths = '.\build\Installation\MaximusAudio.exe','.\build\Installation\MaximusAPO.dll','.\build\Installation\MaximusAudio.ps1','.\build\EffectPack\maximuseffects.cat','.\build\Store\MaximusAudio_4.0.0.0_x64.msix'; foreach ($path in $paths) { $s = Get-AuthenticodeSignature -LiteralPath $path; '{0} | Status={1} | Subject={2} | SelfSigned={3} | Timestamp={4}' -f $path,$s.Status,$s.SignerCertificate.Subject,($s.SignerCertificate.Subject -eq $s.SignerCertificate.Issuer),[bool]$s.TimeStamperCertificate }; Add-Type -AssemblyName System.IO.Compression.FileSystem; $zip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path '.\build\Store\MaximusAudio_4.0.0.0_x64.msix')); try { 'MSIX entries:'; $zip.Entries | ForEach-Object FullName; $r = [IO.StreamReader]::new($zip.GetEntry('AppxManifest.xml').Open()); try { $r.ReadToEnd() } finally { $r.Dispose() } } finally { $zip.Dispose() }
```

```text
.\build\Installation\MaximusAudio.exe | Status=Valid | Subject=CN=Maximus Audio (signature locale) | SelfSigned=True | Timestamp=False
.\build\Installation\MaximusAPO.dll | Status=Valid | Subject=CN=Maximus Audio (signature locale) | SelfSigned=True | Timestamp=False
.\build\Installation\MaximusAudio.ps1 | Status=Valid | Subject=CN=Maximus Audio (signature locale) | SelfSigned=True | Timestamp=False
.\build\EffectPack\maximuseffects.cat | Status=Valid | Subject=CN=Maximus Audio (signature locale) | SelfSigned=True | Timestamp=False
.\build\Store\MaximusAudio_4.0.0.0_x64.msix | Status=Valid | Subject=CN=Maximus Audio (signature locale) | SelfSigned=True | Timestamp=False
```

### INF

```powershell
$verifier = '.\build\cache\driver-deps\effectpack-tools\c\tools\10.0.26100.0\x64\infverif.exe'; if (!(Test-Path -LiteralPath $verifier)) { throw 'InfVerif missing from the cache' }; & $verifier /w .\driver\MaximusEffects.inf .\driver\MaximusEffectsExtension.inf; 'InfVerifExitCode={0}' -f $LASTEXITCODE; exit $LASTEXITCODE
```

```text
InfVerifExitCode=0
```

### Catalog and hashes

```powershell
. .\MaximusAudio.ps1 -Action Test; $tools = Get-BuildTools; $sign = Get-KitTool 'signtool.exe'; foreach ($file in 'MaximusAPO.dll','MaximusEffects.inf','MaximusEffectsExtension.inf') { & $sign verify /pa /c .\build\EffectPack\maximuseffects.cat (Join-Path '.\build\EffectPack' $file); if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE } }; $pairs = @(@('.\src\apo\MaximusAPO.cpp','.\build\cache\Release\MaximusAPO.dll'),@('.\src\tray\TrayApp.cpp','.\build\cache\Release\MaximusAudio.exe')); foreach ($file in '.\build\cache\Release\MaximusAPO.dll','.\build\Installation\MaximusAPO.dll','.\build\EffectPack\MaximusAPO.dll','.\build\cache\Release\MaximusAudio.exe','.\build\Installation\MaximusAudio.exe') { '{0} | SHA256={1}' -f $file,(Get-FileHash -LiteralPath $file).Hash }; 'CMake={0}' -f $tools.CMake
```

```text
Successfully verified: .\build\EffectPack\MaximusAPO.dll
Successfully verified: .\build\EffectPack\MaximusEffects.inf
Successfully verified: .\build\EffectPack\MaximusEffectsExtension.inf
.\build\cache\Release\MaximusAPO.dll | SHA256=13625BACAA5B55A17421C49109923D94532EF5163D59E560B50DB4B46656021A
.\build\Installation\MaximusAPO.dll | SHA256=13625BACAA5B55A17421C49109923D94532EF5163D59E560B50DB4B46656021A
.\build\EffectPack\MaximusAPO.dll | SHA256=13625BACAA5B55A17421C49109923D94532EF5163D59E560B50DB4B46656021A
.\build\cache\Release\MaximusAudio.exe | SHA256=7C908AEF4DB36A8D89AEF10A8DF9F30606FF4CA10DBCE869E81D7B61C15625F5
.\build\Installation\MaximusAudio.exe | SHA256=7C908AEF4DB36A8D89AEF10A8DF9F30606FF4CA10DBCE869E81D7B61C15625F5
```

The `/pa` policy verifies Authenticode and the catalog members here; it does not confer driver certification.

### Fresh cache, unsigned variant

```powershell
$audit = $env:TEMP; $build = Join-Path $audit 'audit-clean-build'; & 'C:\Program Files\CMake\bin\cmake.exe' -S . -B $build -A x64 -DCMAKE_CONFIGURATION_TYPES:STRING=Release -DMAXIMUS_BUILD_APO=ON -DBUILD_TESTING=ON -DMAXIMUS_SIGN=OFF 2>&1 | Tee-Object -FilePath (Join-Path $audit 'audit-clean-build.txt'); if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }; & 'C:\Program Files\CMake\bin\cmake.exe' --build $build --config Release 2>&1 | Tee-Object -FilePath (Join-Path $audit 'audit-clean-build.txt') -Append; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }; & 'C:\Program Files\CMake\bin\ctest.exe' --test-dir $build -C Release --no-tests=error --output-on-failure 2>&1 | Tee-Object -FilePath (Join-Path $audit 'audit-clean-build.txt') -Append; exit $LASTEXITCODE
```

```text
-- The CXX compiler identification is MSVC 19.44.35230.0
100% tests passed out of 5
Total Test time (real) =   7.86 sec
```

## Appendix B - independent limiter measurement

Temporary program run, without any physical audio playback. The sinusoidal projection measures the amplitude of the periodic signal after 100 settling blocks; it is not a standardized True Peak meter.

```cpp
#include "MaximusAudio.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

int main() {
    MaximusConfig cfg{};
    cfg.sample_rate = 48000;
    cfg.max_block_frames = 256;
    cfg.output_mode = MAXIMUS_OUTPUT_SPEAKERS;
    cfg.profile = MAXIMUS_PROFILE_FIDELITY;
    cfg.true_peak_limit_db = -1.0f;
    cfg.channels = 1;
    std::unique_ptr<MaximusEngine, decltype(&maximus_destroy)> engine(maximus_create(&cfg), maximus_destroy);
    if (!engine) return 1;
    constexpr double pi = 3.14159265358979323846;
    std::vector<float> input(256), output(256);
    double peak = 0, cosine = 0, sine = 0;
    unsigned samples = 0;
    for (unsigned block = 0; block < 200; ++block) {
        for (unsigned i = 0; i < 256; ++i) {
            const double phase = (block * 256 + i) * pi / 2 + pi / 4;
            input[i] = static_cast<float>(std::sin(phase));
        }
        if (maximus_process_f32(engine.get(), input.data(), output.data(), 256) != 0) return 2;
        if (block < 100) continue;
        for (unsigned i = 0; i < 256; ++i) {
            if (!std::isfinite(output[i])) return 3;
            const double phase = (block * 256 + i) * pi / 2;
            peak = std::max(peak, std::abs(static_cast<double>(output[i])));
            cosine += output[i] * std::cos(phase);
            sine += output[i] * std::sin(phase);
            ++samples;
        }
    }
    const double amplitude = 2 * std::hypot(cosine, sine) / samples;
    std::printf("Signal=12000Hz Phase=45deg SampleRate=48000 Channels=1 Ceiling=-1.000dB\n");
    std::printf("SamplePeak=%.6f SamplePeakDb=%.3f ReconstructedSineAmplitude=%.6f ReconstructedSineDb=%.3f\n",
                peak, 20 * std::log10(peak), amplitude, 20 * std::log10(amplitude));
    std::printf("ReconstructedSineExceedsCeiling=%s\n",
                amplitude > std::pow(10.0, -1.0 / 20) ? "YES" : "NO");
}
```

Compilation and execution:

```powershell
& $env:ComSpec /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cd /d %TEMP% && cl /nologo /std:c++20 /EHsc /O2 /MT /DMAXIMUS_STATIC /I "<repository>\include" audit-limiter.cpp audit-clean-build\Release\MaximusAudio.lib /Fe:audit-limiter.exe && audit-limiter.exe' 2>&1 | Tee-Object -FilePath "$env:TEMP\audit-limiter.txt"; exit $LASTEXITCODE
```

Output:

```text
audit-limiter.cpp
Signal=12000Hz Phase=45deg SampleRate=48000 Channels=1 Ceiling=-1.000dB
SamplePeak=0.707107 SamplePeakDb=-3.010 ReconstructedSineAmplitude=1.000000 ReconstructedSineDb=-0.000
ReconstructedSineExceedsCeiling=YES
```
