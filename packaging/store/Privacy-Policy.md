# Privacy Policy - Maximus Audio

Last updated: to be filled in at publication.

Maximus Audio is a sound-tuning studio and media player that run on your computer.

## In brief

- **No Maximus Audio account, no telemetry, no advertising, no audience measurement.** The publisher receives no data.
- Online features include playback, direct downloads, searches, radio and TV list updates, online headphone profiles and karaoke lyrics. Automatic lyrics search is on by default; turn it off on the Karaoke page.
- Audio processing, measurements, offline presets, file conversion and tag editing run locally. Online headphone search is optional.

## Data sent to online services

| Feature (triggered by you) | Recipient | Data sent |
|---|---|---|
| Playing a link, a radio station or an IPTV list | The server of the stream you open | The usual playback request for an HTTP stream (IP address, technical information of the request) |
| Radio recording, only when you select **Record** | The station and any redirect hosts | A second HTTP(S) request for the stream, including your IP address and technical request information. No recorded audio is uploaded by the app |
| Radio directory | Radio Browser (`radio-browser.info`) | Selected genre, decade, language or region and station search text; ID of the station you listen to, which counts one click for that station |
| Free-TV channel lists | GitHub (`raw.githubusercontent.com`) | The list you open (a topic, a country or all countries) and the usual HTTPS request (IP address, technical information of the request) |
| **Update list** (TV and IPTV) | GitHub (`iptv-org.github.io`) for the iptv-org list of the same country or language, then the server of each channel in the list | The list requested, then bounded tests for each stream (up to 16 sample steps while checking playlist variants; a busy server can be retried once). Each response is limited to 64 KB for a stream/playlist sample or 4 KB for a media segment. These requests expose the usual IP address and technical request information. Nothing is sent until you click the button |
| Radio updates | Radio Browser and the station servers | Directory queries and sample requests to check streams; servers see your IP address |
| Download | The HTTP(S) host you choose and any redirect hosts | Media URL and normal request information, including your IP address |
| Auto EQ online presets | GitHub (`raw.githubusercontent.com`) | Requests for the public AutoEq index and the selected model's filter file. The detected device name and search terms are filtered locally, not sent as a search query |
| YouTube search | Google (`googleapis.com`) | Search text and your API key |
| SoundCloud search | SoundCloud (`secure.soundcloud.com`, `api.soundcloud.com`) | Your application credentials, then the search text |
| Twitch search | Twitch (`id.twitch.tv`, `api.twitch.tv`) | Your application credentials, then the search text |
| Podcast search | Apple (`itunes.apple.com`) | Search text; episode playback then connects directly to the publisher |
| Audius search and playback | Audius (`api.audius.co` and its media/CDN hosts) | Search text and the selected track request |
| Internet Archive search and playback | Internet Archive (`archive.org`) | Search text, metadata lookup and the selected audio/video request |
| YouTube, SoundCloud and Twitch players | The service concerned | What its official player receives in a browser (IP address, video or track being watched, player cookies). See the privacy policy of each service |
| Karaoke lyrics | LRCLIB (`lrclib.net`) | Artist, title, album and duration of the track, when you start a search or while automatic search is on (on by default; turn it off on the Karaoke page) |
| Title of a web radio | The server of the web radio being played | While automatic search is on: the usual HTTP stream request, with the header that asks for the current song title, every 15 seconds. The title obtained is then used for a lyrics search (see above) |
| Formats report, extensions | Microsoft Store (link opened in the Store app) | No data sent by Maximus Audio |

The Store version does not use public relay proxies or unofficial keyless search for YouTube, SoundCloud or Twitch. Podcasts, Audius and Internet Archive use public APIs. Selecting Audius can request its public trending list.

Only the classic edition offers website search without API keys (on by default; sends your query to the selected site) or optional public proxies (off by default). Refresh and test contact list providers, proxies and test destinations. A relay can see your IP and destination, and read or alter unencrypted traffic. Clear the list or disable fallback in Settings.

The online players are displayed in Microsoft Edge WebView2. Its profile (browser cookies and cache, as in Edge) is located in `%LOCALAPPDATA%\MaximusAudio\WebView2`.

## Local network

- **DLNA casting**: when you search for devices, the studio sends a discovery request (SSDP) on your local network. During casting, a small local server provides the cast file to the chosen device, and to that device only. It stops when the casting ends.
- **Network media**: when you open the Network source, or press **Search** with an empty box there, the studio sends a discovery request (SSDP) on your local network and lists the media servers (DLNA/UPnP) that answer, then reads their folders directly from them. Mapped drives, the computers of the Windows *Network* folder and the shared folders you add are read by Windows with the credentials of your Windows session; the application asks for and stores no password. Nothing is sent outside your local network, and no media is copied.
- **Miracast**: handled by Windows (the *Connect* screen).

## Data processed locally

| Data | Purpose | Retention |
|---|---|---|
| Sound of the audio output ("loopback" capture) | Animation of the visualizers and spectrum of the equalizer view, analyzed in memory, frame by frame | Never recorded or transmitted; capture stopped when no visualizer or equalizer view is displayed |
| Sound of the outputs and microphones where the effect pack is installed | Equalizer, preamp, gain, pitch and effects (on outputs, also Maximus 3D spatial sound) applied in real time by the pack, inside the Windows audio service (`audiodg.exe`) | Transformed in memory, block by block; never recorded or transmitted |
| Microphone samples during an Auto-EQ microphone test or response measurement | Check microphone level or derive a relative frequency-response curve from a test signal | Captured and analyzed locally in memory; raw samples are not saved or transmitted. If you explicitly save a measurement, only its sample rate and frequency/level points are stored in the local device profile |
| Title, artist and playback position of the track currently playing in other applications (Windows media controls) | Synchronization of the karaoke lyrics | Read in memory; sent to LRCLIB only for a lyrics search (see above) |
| Peak level of the output | Mixer meter | Not stored |
| Radio recordings | The original station stream only, not your microphone or system audio | Saved under `Radio` in your Windows Music folder with the station name and timestamp. Files remain after uninstall until you delete them |
| Volume and mute of outputs, microphones and applications | Settings requested by the user | Applied by Windows |
| Files, folders and external media opened in the Player | Playback, nearby subtitles, queues, metadata and cover art | Read in place; saving edits modifies the selected file. Saved playlists, downloads and conversions remain at the destination you choose until you delete them, even after uninstall |
| Names, sizes and attributes of the files on your local disks (**This computer** source) | List the music and videos you can play; the content of the files is not read | Read when you open the source or press **Refresh**, kept in memory for ten minutes; nothing is written to disk or transmitted |
| Settings, profiles, colors, window opacity | Automatic restoration of your choices | `HKEY_CURRENT_USER\Software\MaximusAudio` (subkeys `Studio`, `Player`, `Karaoke`...) and `HKEY_LOCAL_MACHINE\SOFTWARE\MaximusAudio` |
| Favorite radio stations, IPTV lists, shared folders added in the Network source, Player volume | Player library | `HKEY_CURRENT_USER\Software\MaximusAudio\Player` |
| Copies of the Free-TV channel lists | Opening a list when GitHub cannot be reached | `%LOCALAPPDATA%\MaximusAudio\Iptv` (one file per list; you can delete the folder at any time) |
| Channels that answered the last **Update list** | Opening an updated list without testing it again | `%LOCALAPPDATA%\MaximusAudio\Iptv\Checked` (one M3U8 file per list, deleted with a list of your own; you can delete the folder at any time) |
| API keys and application credentials | YouTube, SoundCloud and Twitch searches | `HKEY_CURRENT_USER\Software\MaximusAudio\Services`, **encrypted for your Windows account** (DPAPI); access tokens in memory only |

Outside the user-started Auto-EQ tests described above, the studio does not capture microphone audio; it can adjust microphone volume, mute state and the default input. The effect pack, when an administrator attaches it to a microphone, transforms its sound in real time on the computer without recording or transmitting it.

## Sharing

The publisher does not share any data: it receives none. The data described above goes directly from your computer to the services you choose to use, under their own privacy policies:

- GitHub: https://docs.github.com/site-policy/privacy-policies/github-general-privacy-statement
- Google and YouTube: https://policies.google.com/privacy
- SoundCloud: https://soundcloud.com/pages/privacy
- Twitch: https://www.twitch.tv/p/legal/privacy-notice/
- Apple: https://www.apple.com/legal/privacy/
- Audius: https://audius.co/privacy
- Internet Archive: https://www.archive.org/about/terms.php
- Radio Browser: https://www.radio-browser.info
- LRCLIB: https://lrclib.net

## Deletion

- **Online services**: erase your keys in *Settings > Online services*; delete `%LOCALAPPDATA%\MaximusAudio\WebView2` to erase the players' cookies and cache.
- **Microsoft Store version**: uninstalling it removes its personal settings (the application's private registry).
- **Windows effect pack**: `.\MaximusAudio.ps1 Uninstall`, run from the installation folder, removes `HKEY_LOCAL_MACHINE\SOFTWARE\MaximusAudio`.
- **Classic version**: the settings in `HKEY_CURRENT_USER\Software\MaximusAudio` are kept for a reinstallation; delete this key to erase them.

## Contact

Email: to be filled in.
