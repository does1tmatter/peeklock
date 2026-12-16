# peeklock

**An xtrlock-style screen locker for Wayland.** Your screen keeps updating, but nothing can be clicked or typed until you enter your password.

<p align="center">
  <img src="docs/unlock.png" alt="The peeklock dialog: a password is typed as dots, then the padlock's shackle pops up and swings open" width="100%">
</p>

- **Watch, don't touch.** Every keyboard and mouse is blocked at the kernel level, so videos, builds and dashboards stay visible while locked.
- **Your normal password.** Unlocks through PAM, with a dot for each character you type.
- **Drop-in lock screen** for KDE Plasma and GNOME: hotkey, idle lock and lock before sleep, set up by one command.
- **Works on any layer-shell compositor** too: sway, Hyprland, river and others.
- **Fails safe.** If peeklock crashes, the kernel hands input straight back.

> [!WARNING]
> peeklock is **not a secure session lock**. Anyone who can kill the process (over SSH, or from a TTY your compositor doesn't block) gets input back. Use it to keep people and pets off a screen you want to keep watching.

## Install

Arch (`.pkg.tar.zst`), Fedora (`.rpm`) and Ubuntu 24.04+ (`.deb`) packages are attached to each [release](https://github.com/does1tmatter/peeklock/releases).

```sh
sudo pacman -U peeklock-*.pkg.tar.zst     # Arch
sudo dnf install ./peeklock-*.rpm         # Fedora
sudo apt install ./peeklock_*.deb         # Ubuntu
```

The packages do the whole [one-time setup](#one-time-setup) for you: input access through a udev rule, the PAM file, and `peeklock --setup`, which makes peeklock the lock screen on KDE and GNOME with sensible defaults. Setup runs right after installing for everyone logged in to a desktop, and at the next login for everyone else.

Upgrades don't rerun it: run `peeklock --setup` after an upgrade to pick up what's new. `peeklock --version` shows the installed version. How the packages are built and released: [packaging/README.md](packaging/README.md).

## Use

<p align="center">
  <img src="docs/states.png" alt="Three dialogs: typing a password, 'Incorrect password', and 'Unlocked'">
</p>

| Key | Does |
| --- | --- |
| <kbd>Enter</kbd> | check the password |
| <kbd>Backspace</kbd> | delete one character |
| <kbd>Escape</kbd> | clear what you typed |

```sh
peeklock -t 60            # first time: auto-unlocks after 60 s in case something is wrong
peeklock -l lt            # Lithuanian layout for typing the password
peeklock -l us,lt -o grp:alt_shift_toggle
peeklock -a top           # dialog at the top of the screen instead of the centre
```

- Set the layout with `-l` to match the one you type your password in: peeklock can't read your compositor's layout settings. (The hotkey and idle lock set up by `peeklock --setup` use your desktop's first layout, or the one you pick in `--config`.)
- Run `peeklock -h` for all options.

> [!TIP]
> Locked yourself out? Unlock from another machine with `ssh yourpc pkill peeklock`.

## As your lock screen (KDE Plasma, GNOME)

The packages run `peeklock --setup` once for each user. After building it yourself, run it yourself (KDE needs `swayidle`):

```sh
peeklock --setup          # make it the lock screen
peeklock --config         # change its settings (asks, then sets up again)
peeklock --status         # what is and isn't set up yet
peeklock --undo           # back to the desktop's own lock screen
peeklock --uninstall      # --undo, then remove peeklock
```

`peeklock --config` asks for the keyboard layout you type your password in, the hotkeys, the panel opacity, the dialog position (KDE), automatic checking after N characters, the idle time and locking before sleep. It saves them in `~/.config/peeklock.conf`; you can also edit that file and run `peeklock --setup`.

**Defaults:** your desktop's first keyboard layout, <kbd>Meta</kbd>+<kbd>L</kbd> (<kbd>Super</kbd>+<kbd>L</kbd>), automatic opacity, centred, Enter to check, 5 minutes idle on KDE and GNOME's screen-blank delay on GNOME, lock before sleep.

| | Hotkey | Idle lock |
| --- | --- | --- |
| **KDE** | Meta+L unless you pick others; several are fine. KDE's own lock keeps Meta+L if you give peeklock other keys. | through swayidle |
| **GNOME** | Super+L unless you pick another; one only. | 10 s before GNOME would blank the screen (Settings → Power → Screen Blank). While locked, the screen stays on. |

Either way the desktop's own lock no longer starts on idle or after sleep; peeklock locks before sleep instead (unless you turn that off), so the computer wakes up locked. `loginctl lock-session` and the Leave/power menu's "Lock" still bring up the desktop's own lock.

<details>
<summary><b>Removing peeklock</b></summary>

Removing the package (`pacman -R`, `dnf remove`, `apt remove`) first puts the desktop's own lock screen back for everyone logged in. `peeklock --uninstall` does the same for you and then removes the package (or what `make install` put in place) through `sudo`.

Other users it set up keep their desktop's automatic lock off; their hotkey and idle lock fall back to the desktop's own lock screen. To keep a user from being set up at all, create `~/.config/peeklock-setup.done` before their next login.

</details>

## Build from source

Install the dependencies:

| Distro | Command |
| --- | --- |
| Debian/Ubuntu | `sudo apt install build-essential libgtk-3-dev libgtk-layer-shell-dev libpam0g-dev libxkbcommon-dev libwayland-dev libwayland-bin` |
| Arch | `sudo pacman -S base-devel gtk3 gtk-layer-shell pam libxkbcommon wayland` |
| Fedora | `sudo dnf install gcc make gtk3-devel gtk-layer-shell-devel pam-devel libxkbcommon-devel wayland-devel` |

Then:

```sh
make
sudo make install        # /usr/local/bin/peeklock and /usr/local/lib/peeklock/peeklock-setup
```

`protocol/` holds two blur protocols: `ext-background-effect-v1.xml` (the standard one, from wayland-protocols, MIT; used by current KDE) and `blur.xml` (the older KDE-only one, from plasma-wayland-protocols, LGPL-2.1-or-later). The Makefile turns them into C code with `wayland-scanner`. Where the compositor supports either, the dialog gets a frosted-glass background; elsewhere a plain, more opaque one.

### One-time setup

Only needed when you build it yourself; the packages do all of it.

1. **Allow access to input devices.** Install the udev rule, which gives whoever is logged in at the screen access to keyboards and mice:

   ```sh
   sudo install -Dm644 packaging/70-peeklock.rules /etc/udev/rules.d/70-peeklock.rules
   sudo udevadm control --reload && sudo udevadm trigger --subsystem-match=input --action=change
   ```

   Or add yourself to the `input` group and log out and back in: `sudo usermod -aG input $USER`.

   > [!CAUTION]
   > Either way, **any program you run can then read your keyboard**, which Wayland normally prevents. The packages turn this on when installed. Only use peeklock on a machine you trust.

2. **Create the PAM file** `/etc/pam.d/peeklock`:

   - Debian/Ubuntu: `@include common-auth`
   - Arch/Fedora: `auth include login`

   (You can use another service with `-s`, e.g. `-s swaylock` if swaylock is installed.)

## Notes

- On sway, Hyprland, river, KDE and other layer-shell compositors, the dialog floats above everything. On GNOME it's an XWayland window, centred and kept above the others.
- Keyboards and mice plugged in while locked are grabbed within a second.
- If the program crashes, the kernel gives input back automatically.
- The screenshots above come from `PEEKLOCK_PREVIEW=out.png peeklock`, which renders the dialog to an image without locking (`PEEKLOCK_PREVIEW_OPEN=0.5` shows the padlock halfway open).

## License

GPL-3.0-or-later, see [LICENSE](LICENSE). The blur protocol files in `protocol/` keep their own licenses (LGPL-2.1-or-later and MIT, noted in each file). The background of the animation above is GNOME's Adwaita wallpaper by Jakub Steiner, [CC BY-SA 3.0](https://creativecommons.org/licenses/by-sa/3.0/).
