![Maximus Audio — Windows x64 sound studio](../docs/showcase/banner.png)

<p align="center">
  <a href="#radio">Record live radio</a> ·
  <a href="#studio">Explore the studio</a> ·
  <a href="#windows">Get started</a> ·
  <a href="#build">Build from source</a> ·
  <a href="../README.md">User manual</a>
</p>

**Maximus Audio** brings a Windows media player and sound studio together in one app. Tune in to a radio station, play music from your network, or open a video. Follow along with lyrics, switch to full screen, and shape the sound to suit your setup.

**[Download Maximus Audio for Windows x64](https://github.com/MaxDrLove/MaximusAudio/releases/latest)** — the release page includes the installer package, its SHA-256 checksum, and installation steps.

| 8 studio tabs | 26 visualizer styles | 8 spatial modes |
| :--- | :--- | :--- |
| Player, equalizer, effects, mixer, and more in one window. | From classic spectrum bars to auroras, with custom colors. | From binaural headphones to room speakers, with the optional effects pack. |

<a id="radio"></a>
## Record a live radio stream

1. In **Player → Radio**, choose a station or paste its direct stream link and start playback.
2. Select **Record** below the visualizer. The status shows the elapsed recording time.
3. Select **Stop REC** to save the recording while playback continues.

[![The player recording the Aurora FM demonstration stream. Stop REC and the elapsed-time status are visible.](../docs/showcase/screenshots/radio.png)](../docs/showcase/screenshots/radio.png)

*The player shown during a local test. The demonstration stations are not bundled with the app.*

Recordings go in a **Radio** folder inside your Windows **Music** folder. Each filename contains the station name and recording start time, for example `Aurora FM - 2026-12-19 20-15-00-025.mp3`. Pausing playback, changing station or source, or exiting the app finalizes the recording.

> **This records the radio stream only.** The player opens a second connection to the station and saves its original audio format. It does not record your microphone, desktop audio, notifications, or output effects. The extra stream uses bandwidth and may not be perfectly synchronized with playback.

Supported direct streams include MP3, AAC/ADTS, FLAC, and Ogg Vorbis/Opus. Embedded web players and HLS playlists are not recorded. Respect broadcasters’ terms and only record content you are authorized to save.

<a id="studio"></a>
## Explore the studio

Select any screenshot to view it full size.

<a id="screenshots"></a>
| 3D spatial sound | Equalizer and profiles |
| :--- | :--- |
| [![Room editor with speakers and listening position](../docs/showcase/screenshots/spatial.png)](../docs/showcase/screenshots/spatial.png) | [![Graphic equalizer with audio profile selection](../docs/showcase/screenshots/equalizer.png)](../docs/showcase/screenshots/equalizer.png) |
| Place speakers and the listening position in your room. Adjust the room dimensions and surfaces to see their effect on distances and reverberation. | Shape your own curve, recall a profile, or use Auto EQ to start with headphone-specific correction. |
| **Visualizer** | **Karaoke** |
| [![Disco spectrum with visualizer color controls](../docs/showcase/screenshots/visualizer.png)](../docs/showcase/screenshots/visualizer.png) | [![Synchronized lyrics and karaoke preview](../docs/showcase/screenshots/karaoke.png)](../docs/showcase/screenshots/karaoke.png) |
| Choose a visualizer style and palette. Double-click the tray icon to go full screen. | Show lyrics in the visualizer and adjust their timing if the words appear too early or too late. |

<details>
<summary><strong>Audio effects: independent microphone and speaker controls</strong></summary>

For example, apply chorus to your microphone without affecting your music. Adjust output balance, switch to mono, swap left and right channels, or set the limiter ceiling.

[![Audio effects with separate output and microphone controls](../docs/showcase/screenshots/effects.png)](../docs/showcase/screenshots/effects.png)

</details>

<a id="windows"></a>
## Get started on Windows

**The studio alone** is enough to play media, record radio, and explore the visualizers. Download `MaximusAudio-1.0.0.0-x64.zip` from the [latest release](https://github.com/MaxDrLove/MaximusAudio/releases/latest) and follow its installation steps, or [build the package yourself](#build). Then launch Maximus Audio from the Start menu. The studio opens on the Player. Closing its window hides it in the notification area so radio playback continues. To quit, right-click the tray icon and select **Exit**.

The optional **MaximusAPO** effects pack adds system-wide sound processing on compatible audio devices. On Windows 11 version 24H2 or later, install the pack, then select Maximus Audio in the device’s Windows audio enhancements.

<a id="build"></a>
## Build from source

You need Windows x64, Visual Studio 2022 with the x64 C++ tools, the Windows SDK 10.0.26100 or later, CMake 3.21 or later, and Windows PowerShell 5.1. The first configuration downloads the pinned WebView2 SDK and TagLib archives and verifies their SHA-512 hashes.

```powershell
git clone https://github.com/MaxDrLove/MaximusAudio.git
cd MaximusAudio
.\scripts\MaximusAudio.ps1 Release   # build, test and package into dist\Installation; installs nothing
```

To install, copy the whole `dist\Installation` folder and run `.\MaximusAudio.ps1 Install` from it, or `Install -StudioOnly` to skip the effects pack. `BuildEffectPack` builds the pack. A local build is signed with a self-signed certificate created on your computer; it is not a Microsoft Store release.

Read the [user manual](../README.md) for every feature and installer option, the [contributing guide](../CONTRIBUTING.md) for presets and conventions, the [architecture notes](../docs/Architecture.txt) for the engine, APO and studio, and the [changelog](../CHANGELOG.md).
