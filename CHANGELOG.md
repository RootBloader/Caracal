# Changelog

What changes in each version of Caracal, newest first. Changes from Sunshine
itself are in its own history.

## [Unreleased]

## [2.5.3] - 2026-12-29

- Stopping Caracal no longer waits for a UPnP search to finish. With no IPv6 gateway on the network, that search takes 16 seconds & repeats every two minutes.

## [2.5.2] - 2026-12-29

- Stopping Caracal during a stream, as an update or a Windows restart does, no longer crashes it. It answered the client's open clipboard request after its HTTPS server was gone, so the rest of the stream's cleanup never ran.

## [2.5.1] - 2026-12-29

- The installer is 16 MB smaller & an install takes 44 MB less space. `Caracal.exe` & the four tools no longer carry the debug info that came with the prebuilt FFmpeg & MSYS2 libraries. `Caracal.exe` went from 66 to 48 MB.
- Four Advanced settings that did nothing are gone: Display Restore Delay, HDR Black Screen Workaround, Dummy Plug HDR Workaround & Restore From Original Layout. Changing them had no effect. If `sunshine.conf` still sets one, Caracal ignores the line.
- Saving a pairing replaces `sunshine_state.json` in one step. It used to be rewritten in place, so a power cut at that moment could leave half a file.

## [2.5.0] - 2026-12-28

- The install folder has 11 entries instead of 265 & is 16 MB smaller. The settings window's .NET runtime moved into `app\`. The 13 folders of translated .NET messages & the unused batch files in `scripts\` are gone. Installing over an older version removes its copies of those files, whichever folder it's in.
- The source archive leaves out the FFmpeg, x264, x265, SVT-AV1, AMF & Vulkan sources that the build-deps submodule pulled in. The build never compiled them: it downloads FFmpeg prebuilt, pinned by SHA-256. The 2.4.9 archive was 475 MB.

## [2.4.9] - 2026-12-24

- NVIDIA cards with two or more encoders split each HEVC or AV1 frame between them by default. On an RTX 4080 SUPER at 3440x1440 & 240 fps, the host's part of the delay fell from 4.1 to 2.7 ms. To go back, set NVIDIA Split Encoding to driver_decides.
- Normal quality 7.1 audio plays the subwoofer and both side channels through the correct speakers. The three were swapped with each other.
- Continuous audio sends silence at normal speed while nothing plays. It sent one packet every 100 ms.
- The client microphone reopens the Steam Streaming Microphone when Windows takes it away during a stream. It used to stay silent until the next stream. If five attempts over about eight seconds fail, the microphone stays off until then.
- Opening the client microphone no longer delays the start of a stream's audio.
- A lost client microphone packet is rebuilt from the copy in the next one, and up to 100 ms of lost speech is smoothed over. Duplicate and late packets aren't played twice or out of order.
- The Steam Streaming Microphone becomes the default recording device when the client starts sending microphone audio. The previous device comes back when the stream ends. If it's disconnected then, or Caracal crashes, it comes back after a later stream or when Caracal next starts, once it's connected.
- A separate default communications device is kept when a stream ends. It used to be replaced with the default playback device, and still is if it's disconnected then.
- When an audio sink is set, the stream carries that sink's sound even if Windows' default device changes. If the sink is unplugged, the default device is used until it's back. A stream used to have no audio when the sink was missing at its start.
- The Steam Streaming Speakers no longer stay disabled after Caracal moves the default device off them at its start. Caracal disables them for a moment to do that. If Windows refuses to enable them again, or Caracal stops in between, it tries again at its next start.
- Caracal Color no longer applies the Mac display's colour profile to the streamed display. It made colour-managed apps shift their colours: on a P3 Mac, pure red in Edge left the PC as EA3323. In HDR, Windows ignored it.
- A colour profile that an earlier version left on a display is removed the next time that display is streamed. Those versions forgot about it if the display was disconnected when the stream ended.
- With Caracal Color on, a new virtual display reports the Mac display's HDR peak, between 400 and 2000 nits. It always reported 1000, so on a dimmer display the brightest highlights were cut off. Apps that follow the reported peak, such as Edge, now fit them under it.

## [2.4.8] - 2026-12-22

Caracal streams a Windows PC's desktop and games to [Serval](https://github.com/RootBloader/Serval) on a Mac. It runs on 64-bit Windows 10 and 11.

- **Virtual display.** Each stream gets a display at the resolution and refresh rate the Mac asks for, so a PC with no monitor works.
- **Caracal Cursor.** The pointer moves between the Mac and the PC at the edge of the video.
- **Caracal Clipboard.** Text, images, RTF and HTML copied on one computer paste on the other.
- **Caracal Crate.** Files and folders copied on one computer paste on the other.
- **Caracal Chat.** Plays the Mac's microphone into the Steam Streaming Microphone, using the driver that comes with Steam.
- **Caracal Color.** Applies the Mac display's colour profile to the stream, and can hold SDR white at a set level in HDR.
- **Pairing.** Pairs with a PIN or a signed file on a USB drive. Paired devices can be renamed and removed.
- **Settings.** A settings window opens from the tray, and Serval can change the same settings.
- **Installer.** Updates Caracal and keeps its configuration, or replaces another Sunshine-based host.
- **Source and licenses.** Caracal's window links to its source code, and the installer includes the license of each bundled library.
