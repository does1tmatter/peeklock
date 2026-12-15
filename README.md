# peeklock

An xtrlock-style locker for Wayland. It blocks every keyboard and mouse at the kernel level, so your screen keeps updating but nothing can be clicked or typed. A small dialog shows a dot for each character you type. Type your normal login password and press Enter to unlock.

## Packages

Arch (`.pkg.tar.zst`), Fedora (`.rpm`) and Ubuntu 24.04+ (`.deb`) packages are attached to each [release](https://github.com/does1tmatter/peeklock/releases). They install `/etc/pam.d/peeklock` and `/usr/share/peeklock/kde-setup.sh`, so step 2 of the setup is done for you. How they are built and released: [packaging/README.md](packaging/README.md).

```sh
sudo pacman -U peeklock-*.pkg.tar.zst
sudo dnf install ./peeklock-*.rpm
sudo apt install ./peeklock_*.deb
```

## Build

Install the dependencies:

- Debian/Ubuntu: `sudo apt install build-essential libgtk-3-dev libgtk-layer-shell-dev libpam0g-dev libxkbcommon-dev libwayland-dev libwayland-bin`
- Arch: `sudo pacman -S base-devel gtk3 gtk-layer-shell pam libxkbcommon wayland`
- Fedora: `sudo dnf install gcc make gtk3-devel gtk-layer-shell-devel pam-devel libxkbcommon-devel wayland-devel`

`protocol/` holds two blur protocols: `ext-background-effect-v1.xml` (the standard one, from wayland-protocols, MIT; used by current KDE) and `blur.xml` (the older KDE-only one, from plasma-wayland-protocols, LGPL-2.1-or-later). The Makefile turns them into C code with `wayland-scanner`. Where the compositor supports either, the dialog gets a frosted-glass background; elsewhere it is just see-through.

Then:

```sh
make
sudo make install        # installs to /usr/local/bin/peeklock
```

## One-time setup

1. **Allow access to input devices.** Add yourself to the `input` group, then log out and back in:

   ```sh
   sudo usermod -aG input $USER
   ```

   This also lets any program you run read your keyboard, so only do it on a machine you trust.

2. **Create the PAM file** `/etc/pam.d/peeklock`:

   - Debian/Ubuntu: `@include common-auth`
   - Arch/Fedora: `auth include login`

   (You can use another service with `-s`, e.g. `-s swaylock` if swaylock is installed.)

## Use

```sh
peeklock -t 60            # first time: auto-unlocks after 60 s in case something is wrong
peeklock -l lt            # Lithuanian layout for typing the password
peeklock -l us,lt -o grp:alt_shift_toggle
peeklock -a top           # dialog at the top of the screen instead of the centre
```

- **Enter** checks the password. **Backspace** deletes one character. **Escape** clears what you typed.
- Set the layout with `-l` to match the one you type your password in. The program can't read your compositor's layout settings.
- If anything goes wrong, you can unlock from another machine with `ssh yourpc pkill peeklock`. If the program crashes, the kernel gives input back automatically.

## KDE Plasma: use as the lock screen

```sh
sudo pacman -S swayidle   # or your distro's package
kde/setup.sh              # ARGS="-p 20 -L 5" IDLE=300 are the defaults
```

Then log out and back in. Meta+L, Meta+Shift+Q and 5 minutes idle start peeklock. KDE's own lock is unbound and no longer locks on idle or after sleep, so nothing locks after resume. `loginctl lock-session` and the Leave menu's "Lock" still bring up KDE's lock: Plasma has no setting to stop that.

To undo: restore `~/.config/kglobalshortcutsrc.bak-peeklock` and `~/.config/kscreenlockerrc.bak-peeklock` (drop the suffix), delete `~/.config/autostart/swayidle-peeklock.desktop`, and log in again.

## Notes

- On sway, Hyprland, river, KDE and other layer-shell compositors, the dialog floats above everything. On GNOME it's an ordinary window.
- Keyboards and mice plugged in while locked are grabbed within a second.
- This is not a secure session lock. Anyone who can kill the process, through SSH or a TTY your compositor doesn't block, gets input back. Use it to keep people and pets off a screen you want to keep watching.
