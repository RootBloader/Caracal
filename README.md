# Caracal

Caracal is the Windows host for [Serval](https://github.com/RootBloader/Serval), a macOS game-streaming client. You need both. Serval only lists hosts that advertise `_caracal._tcp` and report the Caracal protocol version it speaks, and its README describes the Mac side of each feature below.

It runs on 64-bit Windows 10 and 11. Video is encoded on an NVIDIA, Intel or AMD GPU, or in software when none of those work. On Windows 11 23H2 and later it captures the screen with Windows.Graphics.Capture; older versions use Desktop Duplication.

## Screenshots

<table>
  <tr>
    <td align="center"><a href="screenshots/simple.png"><img src="screenshots/simple.png" width="360" alt="Caracal settings window, Simple view"></a><br><b>Simple</b></td>
    <td align="center"><a href="screenshots/advanced.png"><img src="screenshots/advanced.png" width="360" alt="Caracal settings window, Advanced view"></a><br><b>Advanced</b></td>
  </tr>
</table>

## Installing

Run the installer from the [Releases page](https://github.com/RootBloader/Caracal/releases). It asks for administrator rights and isn't code-signed yet. It registers the service, firewall rules, virtual display driver and that driver's certificate, then starts Caracal and opens its window.

What it does with an existing host depends on which one it finds:

- **Caracal.** Choose Update to keep the settings, certificates and paired devices, or Reinstall to delete them.
- **Sunshine, Apollo or Vibeshine.** Setup removes it, including its settings and paired clients. They can't be carried over.

To pair, start pairing in Serval, choose **Pair a Device** from Caracal's tray icon, and type the four-digit PIN that Serval shows.

Configuration and the log live in `C:\Program Files\Caracal\config\` (`sunshine.conf`, `sunshine.log`).

### Optional drivers

The installer leaves three drivers out. Choose **Open Caracal** from the tray icon and install the ones you want under Extensions.

| Driver | Without it |
| --- | --- |
| ViGEmBus | Controllers connect but do nothing in Windows |
| Steam Streaming Speakers | Caracal captures the default output device, so the PC's speakers play the stream's sound too |
| Steam Streaming Microphone | Caracal Chat has no microphone to play into |

The two Steam drivers are installed from Steam's own files, so Steam has to be on the PC. A reinstall removes ViGEmBus, and you'll need to install it again. An update keeps it.

## What the host does

- **Virtual display.** Each stream gets a display at the resolution and refresh rate the Mac asks for, so a PC with no monitor works and so do modes your monitor can't show. Display changes run in a separate helper process. A Windows display call that hangs can't take the host down.
- **Caracal Cursor.** Hands the pointer back and forth with the Mac at the edge of the video, mapping positions through the capture rectangle so they land within one Windows pixel.
- **Caracal Clipboard.** Moves text, images, RTF and HTML between the Windows clipboard and the Mac's.
- **Caracal Crate.** Files and folders copied on either side paste on the other, and a paste into Explorer shows Explorer's own progress dialog. Transfers have their own threads and connections, and a rate limit keeps them from crowding out the stream. Serval sets the limit; `crate_rate_mbps` (1000 by default) applies to a client that doesn't.
- **Caracal Chat.** Plays the Mac's microphone into the Steam Streaming Microphone, so games and Discord see an ordinary Windows input.
- **Caracal Color.** Holds SDR white at the level the Mac asks for during an HDR stream, so white matches on both. The virtual display also reports the Mac display's HDR peak, and apps that follow it fit their highlights under it.
- **Jumpstart.** Pairs from a signed file on a USB drive, with no PIN and no monitor attached.
- **Settings.** The window that opens from the tray edits the configuration. Serval can edit it too, from a schema the host serves, except for the commands that run on the PC.

## Network

TCP 9411 carries the TLS API, pairing, clipboard and files. RTSP uses TCP 9412. Input, video and audio have separate UDP sockets on 9413, 9414 and 9415.

To stream from outside the local network, forward all five ports to the PC, or turn on Automatic Router Forwarding (UPnP) in the settings. It's off by default.

## Building

Install [MSYS2](https://www.msys2.org) and the .NET 8 SDK. Then, in an MSYS2 UCRT64 shell:

```bash
pacman -S git mingw-w64-ucrt-x86_64-{boost,cmake,cppwinrt,curl-winssl,MinHook,miniupnpc,onevpl,openssl,opus,toolchain}
git clone https://github.com/RootBloader/Caracal.git
cd Caracal
git submodule update --init
git -C third-party/moonlight-common-c submodule update --init
./build.sh --installer
```

moonlight-common-c is the only submodule whose own submodules, ENet and nanors, are part of the build, so leave out `--recursive`. The installer goes to `build/cpack_artifacts`. Leave out `--installer` to build only the host and settings window, and add `--debug` for a debug build. The first build downloads FFmpeg, googletest and the ViGEmBus installer from GitHub. Build numbers start at 3447 and increase with each commit. Use a full clone or the release’s `-src.tar.gz` archive, which includes the build number in `CARACAL_BUILD`.

After a build, `./test.sh` builds and runs the tests.

Pull requests are welcome. Run the tests first and say what you tested.

## Releasing

GitHub doesn't run the tests or build the installer, so do both before pushing.

1. Put the new version in `CARACAL_VERSION`.
2. In `CHANGELOG.md`, change `[Unreleased]` to `[x.y.z] - YYYY-MM-DD` and add an empty `[Unreleased]` above it. Commit both changes as `Release x.y.z`.
3. Run `./build.sh --installer`, then `./test.sh`. Don't release if a test fails.
4. Install it over an existing copy and check a stream.
5. Push. The Release workflow sees the new version and drafts a GitHub release with that changelog section and the source. It stops if the version or changelog is wrong.
6. Attach the installer to the draft and publish it.

To change something before publishing, delete the draft, push the fix, then run the Release workflow by hand from the Actions tab.

## Where the code came from

Caracal is a fork of [LizardByte/Sunshine](https://github.com/LizardByte/Sunshine) with the Linux, macOS and FreeBSD backends and the web UI removed. Its display stack comes from [Nonary/vibeshine](https://github.com/Nonary/vibeshine): `libdisplaydevice` (Nonary's `display_rework_v2` fork), `nvapi` and `libvirtualdisplay`. From vibeshine's frame limiter, only the virtual-display capture policy came across.

## License

Changes © 2026 Thomas Finnell. Caracal is available under the [GPL-3.0](LICENSE), inherited from Sunshine, whose code belongs to its contributors. It links `libdisplaydevice`, which is under the AGPL-3.0, so section 13 of that license applies to the combined program: if you change Caracal and let people use it over a network, offer them your source. The source link in Quick Settings opens the matching release. Serval lists host releases under Settings > Licenses. Forks need to link to their own source. [NOTICE](NOTICE) lists the third-party code, and the installer puts license files and [additional notices](THIRD-PARTY-NOTICES.txt) in `licenses`. The name Caracal identifies these releases; a fork should use its own.
