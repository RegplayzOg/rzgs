![rzgs](https://raw.githubusercontent.com/RegplayzOg/rzgs/main/docs/pictures/hero.png)

**New in 1.1.0**
- USB sticks, USB disks and phones that are plugged into your Linux laptop can show up on this PC, as if they were plugged in here. Pick them in [rzgc](https://github.com/RegplayzOg/rzgc) 1.2.0 or newer.
- This only works on Windows, and it is off until you allow it. In the rzgs app, open the device and turn on **Plug its USB devices into this PC**. If the USB driver is missing, **Get the driver** is right below it.
- Only allow it for devices you trust, because they can then act as any USB device here, even a keyboard.

**Windows 10 and 11:** open `rzgs-windows-x64-setup.exe`. It is not signed, so Windows may warn you: click **More info**, then **Run anyway**. If you have Apollo, your settings and paired devices are taken over and Apollo is removed.

**Arch Linux:** download `rzgs-arch-x86_64.pkg.tar.zst`, then `sudo pacman -U ./rzgs-arch-x86_64.pkg.tar.zst`

**Ubuntu 24.04:** download `rzgs-ubuntu-24.04-amd64.deb`, then `sudo apt install ./rzgs-ubuntu-24.04-amd64.deb`

**Other Linux:** download `rzgs-linux-x86_64.AppImage` and allow it to run. Start it once with `--install`, restart the PC, then open it. If you move the AppImage later, run `--install` again, because the start-up file remembers where it is.

The Linux versions are new and little tested. The file browser and the virtual screen only work on Windows for now. The AppImage can't show a GNOME or KDE desktop on Wayland, so use X11 there, or one of the packages above.

Something doesn't work? [Tell me here](https://github.com/RegplayzOg/rzgs/issues).

Connect with [rzgc](https://github.com/RegplayzOg/rzgc) (Windows and Linux) or [rzgc-m](https://github.com/RegplayzOg/rzgc-m) (Android).
