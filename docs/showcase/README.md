![Maximus Audio — Windows x64 sound studio](./banner.png)

<p align="center">
  <a href="#radio">Record live radio</a> ·
  <a href="#studio">Explore the studio</a> ·
  <a href="#windows">Get started</a> ·
  <a href="#screenshots">Screenshots</a>
</p>

**Maximus Audio** brings a Windows media player and sound studio together in one app. Tune in to a radio station, play music from your network, or open a video. Follow along with lyrics, switch to full screen, and shape the sound to suit your setup.

| 8 studio tabs | 26 visualizer styles | 8 spatial modes |
| :--- | :--- | :--- |
| Player, equalizer, effects, mixer, and more in one window. | From classic spectrum bars to auroras, with custom colors. | From binaural headphones to room speakers, with the optional effects pack. |

<a id="radio"></a>
## Record a live radio stream

1. In **Player → Radio**, choose a station or paste its direct stream link and start playback.
2. Select **Record** below the visualizer. The status shows the elapsed recording time.
3. Select **Stop REC** to save the recording while playback continues.

[![The player recording the Aurora FM demonstration stream. Stop REC and the elapsed-time status are visible.](./screenshots/radio.png)](./screenshots/radio.png)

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
| [![Room editor with speakers and listening position](./screenshots/spatial.png)](./screenshots/spatial.png) | [![Graphic equalizer with audio profile selection](./screenshots/equalizer.png)](./screenshots/equalizer.png) |
| Place speakers and the listening position in your room. Adjust the room dimensions and surfaces to see their effect on distances and reverberation. | Shape your own curve, recall a profile, or use Auto EQ to start with headphone-specific correction. |
| **Visualizer** | **Karaoke** |
| [![Disco spectrum with visualizer color controls](./screenshots/visualizer.png)](./screenshots/visualizer.png) | [![Synchronized lyrics and karaoke preview](./screenshots/karaoke.png)](./screenshots/karaoke.png) |
| Choose a visualizer style and palette. Double-click the tray icon to go full screen. | Show lyrics in the visualizer and adjust their timing if the words appear too early or too late. |

<details>
<summary><strong>Audio effects: independent microphone and speaker controls</strong></summary>

For example, apply chorus to your microphone without affecting your music. Adjust output balance, switch to mono, swap left and right channels, or set the limiter ceiling.

[![Audio effects with separate output and microphone controls](./screenshots/effects.png)](./screenshots/effects.png)

</details>

<a id="windows"></a>
## Get started on Windows

**The studio alone** is enough to play media, record radio, and explore the visualizers. After installation, launch Maximus Audio from the Start menu. The studio opens on the Player. Closing its window hides it in the notification area so radio playback continues. To quit, right-click the tray icon and select **Exit**.

The optional **MaximusAPO** effects pack adds system-wide sound processing on compatible audio devices. On Windows 11 version 24H2 or later, install the pack, then select Maximus Audio in the device’s Windows audio enhancements.

This repository contains the illustrated product tour and screenshots—not an installer or the application source code.
