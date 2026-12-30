![rzgs: stream your PC to your other devices](docs/pictures/hero.png)

# rzgs

The program that runs on the PC you want to use from somewhere else. rzgs is a fork of [Apollo](https://github.com/ClassicOldSong/Apollo), which is a fork of [Sunshine](https://github.com/LizardByte/Sunshine). It has its own Windows app, so you don't need the web page to set it up.

Connect to it with [rzgc](https://github.com/RegplayzOg/rzgc) on Windows and Linux, or [rzgc-m](https://github.com/RegplayzOg/rzgc-m) on Android.

> **There is no download yet.** rzgs has only been tested on one PC so far. You can [build it yourself](#building).

## What is different from Apollo

<table>
<tr>
<td width="50%" valign="top"><img src="docs/pictures/home.png" alt="The home page with a connected phone"><br><b>A real app</b><br>See who is connected and what is running, stop it, or pair a new phone or computer.</td>
<td width="50%" valign="top"><img src="docs/pictures/device.png" alt="What one phone is allowed to do"><br><b>Rights for every device</b><br>Choose for each device if it can control the PC, copy text, open files or send files. The first device you pair can do everything, and later ones can only watch until you allow more.</td>
</tr>
<tr>
<td width="50%" valign="top"><img src="docs/pictures/settings.png" alt="The settings page"><br><b>Settings in plain words</b><br>About 100 settings with a short explanation and a search. They save by themselves, and most work without a restart.</td>
<td width="50%" valign="top"><img src="docs/pictures/apps.png" alt="The list of apps"><br><b>Your apps</b><br>Add games and programs with a cover picture, and start or stop them from the PC.</td>
</tr>
</table>

- **Files on your phone.** With rzgc-m you can look through the PC's folders and copy files in both directions. It uses the same paired and encrypted connection as the stream.
- **Stays connected in the background.** When you switch to another app on your phone, the PC sends about one picture a second until you come back.
- **A new menu next to the clock.** It is black and gray like the app and shows who is connected.

<sub>The pictures show the app with sample names.</sub>

## Building

rzgs is made for Windows. The files for Linux and macOS are still here from Apollo, but they have not been tested with these changes.

**The server:** follow the [building guide](docs/building.md) for Windows, and clone this repository instead of Apollo:

```
git clone --recurse-submodules https://github.com/RegplayzOg/rzgs.git
```

**The app:** install [Rust](https://rustup.rs), then:

```
cd app
cargo build --release
```

Put `rzgs.exe` from `app/target/release` in the same folder as the server.

The service, the settings folder and some file names are still called Apollo or Sunshine, so an existing Apollo setup keeps working.

## Credits and license

rzgs is built on [Apollo](https://github.com/ClassicOldSong/Apollo) by ClassicOldSong and [Sunshine](https://github.com/LizardByte/Sunshine) by LizardByte and their contributors, and is not affiliated with them. Like them, it is free software under the [GNU General Public License v3](LICENSE).
