# Publishing on the Microsoft Store - Maximus Audio

## Contents of this folder

| File | Purpose |
|---|---|
| `Package.appxmanifest` | MSIX manifest template (tokens `{{IdentityName}}`, `{{Publisher}}`, `{{PublisherDisplayName}}`, `{{Version}}`; the version is the product version) |
| `Store.json` | Package identity, publisher, signing certificate and timestamp |
| `Store-Listing.md` | Store listing texts (description, features, keywords, screenshots) |
| `Privacy-Policy.md` | Privacy policy to publish at a web address |
| `Certification.md` | This document: procedure and notes for testers |

The logos (24 PNG files, scales 100/200 and target sizes 16 to 256 px) are generated from `resources\MaximusAudio.svg`; they are not kept in the sources.

## Procedure

1. **Partner Center**: reserve the name "Maximus Audio", then open *Product management > Product identity*.
2. Copy into `Store.json`:
   - `IdentityName` ← *Package/Identity/Name*;
   - `Publisher` ← *Package/Identity/Publisher* (`CN=...`);
   - `PublisherDisplayName` ← *Package/Properties/PublisherDisplayName*;
   - `PrivacyPolicyUrl` ← the public HTTPS URL of the completed policy (contact and date required).
   - Leave `Version` out of `Store.json`: the MSIX version is the product version of `CMakeLists.txt` (`1.0.0.0` for the first submission; raise it for every update, keeping the revision at zero). Replace the example origin in `kEmbedHost` and `kEmbedPage` with a domain you control.
3. Signing:
   - the package is always signed with a certificate whose subject is exactly `Publisher`: the one identified by `SigningThumbprint` (store `CurrentUser\My` or `LocalMachine\My`) or, if that is empty, a self-signed local certificate created once with that subject;
   - for submission, this local certificate is enough: the Store re-signs the package;
   - for a local trial, keep `CN=Maximus Audio (signature locale)`: it is the project's certificate, already trusted by the classic installation.
4. From the root of the sources:

   ```powershell
   .\scripts\MaximusAudio.ps1 StorePackage -ForSubmission
   ```

   Omit `-ForSubmission` for local testing. The switch rejects known placeholders, notifies you of invalid versions and does **not** upload anything or verify ownership. The build runs the tests and stages the Store component only. Output: `dist\Store\MaximusAudio_<version>_x64.msix` and, for a local signature, a matching `.cer`. Other versions and the classic installation kit are not replaced.
5. Verify the identity and policy URL, run the Windows App Certification Kit (`appcert.exe`, Windows SDK) and test the complete install, launch and uninstall cycle in an isolated Windows environment.
6. Submit the `.msix` under *Packages*, then fill in the listing (`Store-Listing.md`), the privacy policy address and the notes below.

Local trial on a clean test VM with the test certificate trusted and **no existing MaximusAudio.Studio package**. Windows refuses to downgrade a package of the same identity: remove an older trial package first.

```powershell
if (Get-AppxPackage MaximusAudio.Studio) { throw 'Use a clean VM.' }
Add-AppxPackage .\dist\Store\MaximusAudio_1.0.0.0_x64.msix
# Start > Maximus Audio opens the studio
Get-AppxPackage MaximusAudio.Studio | Where-Object Version -eq '1.0.0.0' | Remove-AppxPackage
```

## Package behavior

- **Startup**: startup task `MaximusAudioTray` (notification area icon at sign-in, can be turned off in *Settings > Apps > Startup*). Launching from the Start menu opens the studio; launching it a second time brings the existing studio to the foreground.
- **Tray icon**: Windows 11 puts a new notification-area icon in the overflow menu. The packaged app does not change the taskbar settings (policy 10.2.8: supported methods and the user's consent only): the user shows the icon in *Settings > Personalization > Taskbar > Other system tray icons*. The classic version still shows it once on first run.
- **Command line**: app execution alias `MaximusAudio.exe` (`--status`, `--profile`, `--help`). `--output` does not change default devices in packaged mode.
- **Restricted capability** `runFullTrust`: native Win32 application (C++). **Device capability** `microphone`: only the Auto EQ tests that the user starts (microphone level, response measurement) capture the microphone, analyzed in memory and never recorded or sent; the rest of the studio only adjusts the volume of microphones without capturing their sound.
- **Network capabilities** `internetClient` (Player, searches, lyrics) and `privateNetworkClientServer` (DLNA casting on the local network). A `runFullTrust` application is not subject to them, but they inform the user on the Store listing.
- **Online players**: Microsoft Edge WebView2 control. The runtime is provided by Windows 11 and is not included in the package. `THIRD-PARTY-NOTICES.txt` is included in the package.

## Caveats to be aware of

1. **Audio processing is not distributed by the Store.** The audio processing object (`MaximusAPO.dll`, loaded by `audiodg.exe`) is installed with an INF driver: by `MaximusAudio.ps1 InstallEffectPack` as administrator, or, in production, by a signed driver submitted to the Hardware Dev Center (Windows Update). Without this pack, the studio manages outputs, microphones, the mixer, Windows spatial sound, the visualizers, the Player and Karaoke; the equalizer and the effects state that the pack is not installed. The Store listing says so.
2. **Pack settings**: `HKEY_LOCAL_MACHINE\SOFTWARE\MaximusAudio` is created by the pack installation with write access for the Users group; the packaged studio writes to it directly (the key is outside the package).
3. **Separate profiles**: Windows virtualizes the package's writes under `HKEY_CURRENT_USER`. Profiles and colors changed in the Store version are private to that version and removed when it is uninstalled; the classic version keeps its own.
4. **Default device**: packaged mode opens Windows Sound settings instead of calling `IPolicyConfig`.
5. **Signing**: the Store re-signs the package; the project's local certificate is only for testing.
6. **Online services**: public proxy fallback and unofficial keyless searches are unavailable in packaged mode. Review `docs\Licenses-and-Third-Party-Services.md`, including commercial agreements, lyrics licensing, the player domain and HDR testing.
7. **Third-party content**: no TV channel, IPTV list, API key or lyrics are bundled. Downloads are for authorized direct files only, not official embedded players.

## Notes for testers (to copy into the submission)

> Maximus Audio is a Win32 (runFullTrust) audio studio and media player. Open it from the Start menu: the main window appears; the notification area icon gives access to the quick menu (right-click).
> Pages you can test without special hardware: Mixer (start audio playback), Devices (outputs and microphones), Spatial (Windows Sonic), Visualizer (animated demo preview without sound, then live during playback), Player (Radio source: choose a genre, then a station; or open a video or audio file), Karaoke (lyrics of the current track; enter an artist and a title, then Search).
> Searching on YouTube, SoundCloud or Twitch uses the user's API keys (Settings > Online services). Opening a supported link uses the official player. To test Download, use your own direct audio/video file URL. Convert a local file to a new name. In Auto EQ > Headphones, Search online loads the public AutoEq catalog and Load preset imports a draft.
> The equalizer and real-time effects require the Maximus Audio Windows effect pack, installed separately by an administrator; without it, these pages say so.
> Equalizer > Auto EQ: the microphone peak level and the acoustic response measurement buttons are the only functions that capture the microphone, and only when the user starts them; a tester without a microphone can skip them.
> No Maximus Audio account, no telemetry; network connections only for the online features requested by the user (see the privacy policy).
