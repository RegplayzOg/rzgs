![rzgs: stream your PC to your other devices](docs/pictures/hero.png)

# rzgs

The program that runs on the PC you want to use from somewhere else. rzgs is a fork of [Apollo](https://github.com/ClassicOldSong/Apollo), which is a fork of [Sunshine](https://github.com/LizardByte/Sunshine). It has its own app, so you don't need the web page to set it up.

Connect to it with [rzgc](https://github.com/RegplayzOg/rzgc) on Windows and Linux, or [rzgc-m](https://github.com/RegplayzOg/rzgc-m) on Android.

## Download

| Your PC | File | How to install |
| --- | --- | --- |
| **Windows 10 and 11** | [rzgs-windows-x64-setup.exe](https://github.com/RegplayzOg/rzgs/releases/latest/download/rzgs-windows-x64-setup.exe) | Open it and follow the steps |
| **Arch Linux** | [rzgs-arch-x86_64.pkg.tar.zst](https://github.com/RegplayzOg/rzgs/releases/latest/download/rzgs-arch-x86_64.pkg.tar.zst) | Download it, then `sudo pacman -U ./` and the file name |
| **Ubuntu 24.04** | [rzgs-ubuntu-24.04-amd64.deb](https://github.com/RegplayzOg/rzgs/releases/latest/download/rzgs-ubuntu-24.04-amd64.deb) | Download it, then `sudo apt install ./` and the file name |
| **Other Linux** | [rzgs-linux-x86_64.AppImage](https://github.com/RegplayzOg/rzgs/releases/latest/download/rzgs-linux-x86_64.AppImage) | Allow it to run, start it once with `--install`, restart the PC, then open it |

- **Windows warns you about the file?** The installer is not signed. Click **More info**, then **Run anyway**.
- **Do you have Apollo on Windows?** The installer takes over your settings and paired devices and then removes Apollo, so you don't have to pair again.
- **Linux is new and little tested.** The file browser and the virtual screen only work on Windows for now. The AppImage can't show a GNOME or KDE desktop on Wayland, so use X11 there, or one of the packages above. If you move the AppImage later, run `--install` again, because the start-up file remembers where it is.
- **The app doesn't open?** It needs a working graphics driver. Without one you can still use the web page: `https://localhost:47990`

Something doesn't work? [Tell me here](https://github.com/RegplayzOg/rzgs/issues).

## What is different from Apollo

<table>
<tr>
<td width="50%" valign="top"><img src="docs/pictures/home.png" alt="The home page with a connected phone"><br><b>A real app</b><br>See who is connected and what is running, stop it, or pair a new phone or computer.</td>
<td width="50%" valign="top"><img src="docs/pictures/device.png" alt="What one phone is allowed to do"><br><b>Rights for every device</b><br>Choose for each device if it can control the PC, copy text, open files or send files. The first device you pair can do everything except plug in USB devices, and later ones can only watch until you allow more.</td>
</tr>
<tr>
<td width="50%" valign="top"><img src="docs/pictures/settings.png" alt="The settings page"><br><b>Settings in plain words</b><br>About 100 settings with a short explanation and a search. They save by themselves, and most work without a restart.</td>
<td width="50%" valign="top"><img src="docs/pictures/apps.png" alt="The list of apps"><br><b>Your apps</b><br>Add games and programs with a cover picture, and start or stop them from the PC.</td>
</tr>
</table>

- **Files on your phone.** With rzgc-m you can look through the PC's folders and copy files in both directions. It uses the same paired and encrypted connection as the stream.
- **USB sticks and phones from your laptop.** With rzgc on a Linux laptop, a USB stick, a USB disk or a phone that is plugged into the laptop can show up on this PC. It works on Windows, needs the free [usbip-win2](https://github.com/vadimgrn/usbip-win2) driver, and is off until you allow it for a device.
- **Stays connected in the background.** When you switch to another app on your phone, the PC sends about one picture a second until you come back.
- **A new menu next to the clock.** It is black and gray like the app and shows who is connected.

<sub>The pictures show the app with sample names.</sub>

## Building

You only need this if you want to change rzgs yourself. The files for macOS are still here from Apollo, but they have not been tested with these changes.

**The server:** follow the [building guide](docs/building.md), and clone this repository instead of Apollo:

```
git clone --recurse-submodules https://github.com/RegplayzOg/rzgs.git
```

**The app:** install [Rust](https://rustup.rs), then:

```
cd app
cargo build --release
```

Put `rzgs.exe` (or `rzgs` on Linux) from `app/target/release` in the same folder as the server. The files on the release page are made by [this workflow](.github/workflows/release.yml).

The service, the settings folder and some file names are still called Apollo or Sunshine, so an existing Apollo setup keeps working.

## Credits and license

rzgs is built on [Apollo](https://github.com/ClassicOldSong/Apollo) by ClassicOldSong and [Sunshine](https://github.com/LizardByte/Sunshine) by LizardByte and their contributors, and is not affiliated with them. Like them, it is free software under the [GNU General Public License v3](LICENSE).
