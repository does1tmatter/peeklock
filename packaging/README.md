# Packaging and CI

How peeklock is packaged for Arch, Fedora and Ubuntu, how CI builds and tests the packages, and how to cut a release.

## Layout

| Path | What |
|---|---|
| `arch/PKGBUILD` | Arch package (`.pkg.tar.zst`) |
| `fedora/peeklock.spec` | Fedora package (`.rpm`) |
| `debian/` | Ubuntu/Debian package (`.deb`), native format. Copied to `debian/` at the source root at build time |
| `peeklock.pam` | `/etc/pam.d/peeklock` for Arch and Fedora (`auth include login`) |
| `debian/peeklock.pam` | The same for Debian/Ubuntu (`@include common-auth`), installed by `dh_installpam` |
| `debian/copyright` | Licenses for the `.deb` (see Licenses below) |
| `70-peeklock.rules` | udev rule: the user at the seat may open keyboards, mice, touchpads, touchscreens and tablets |
| `peeklock-setup.desktop` | `/etc/xdg/autostart` entry that runs `peeklock --login` at each login; it sets up once per user |
| `debian/postinst` | Reloads udev and re-triggers input devices after install (Fedora: `%post`; Arch: pacman's own udev hook), and on a fresh install sets up logged-in users |
| `arch/peeklock.install` | Arch's install hooks: sets up logged-in users on a fresh install, undoes it for them before removal |
| `debian/prerm` | Undoes the setup for logged-in users before removal (Fedora: `%preun`; Arch: `pre_remove`) |
| `../.github/workflows/packages.yml` | CI: builds all three, runs the GNOME test, publishes releases |
| `../tests/gnome.sh`, `../tests/type.py` | GNOME lock/unlock smoke test (CI only, see below) |

All three packages build with the top-level `Makefile` and install the same files:

- `/usr/bin/peeklock`, and `/usr/lib/peeklock/peeklock-setup`, the script behind `peeklock --setup`, `--config`, `--status`, `--undo`, `--uninstall`
- `/etc/pam.d/peeklock`, kept across upgrades if the user edits it
- `/usr/lib/udev/rules.d/70-peeklock.rules`
- `/etc/xdg/autostart/peeklock-setup.desktop`

`swayidle` is a dependency everywhere: `peeklock --setup` uses it for the idle lock on KDE.

A package can't change users' desktop settings itself: install scripts run as root, outside any session, and distro policy forbids touching home directories. So setup runs as each user, inside their session: right after a fresh install, the install script has each logged-in user's systemd instance run `peeklock --sessions` → `--login` (`systemd-run --user --machine=USER@`); everyone else gets it from the autostart entry at their next login. Upgrades don't rerun it. Removing the package does the reverse first: `peeklock --sessions-undo` runs `--undo` for each logged-in user. Users who aren't logged in then keep the desktop settings setup changed (auto-lock off); their hotkey and idle lock fall back to the desktop's own lock screen.

## CI

`packages.yml` runs on pushes to `master`, on pull requests, on `v*` tags, and manually from the Actions tab.

| Job | Runs on | Does |
|---|---|---|
| `source` | ubuntu-latest | Works out the version and makes `peeklock-<version>.tar.gz` with `git archive` |
| `arch` | `archlinux:latest` container | Builds the PKGBUILD from that tarball with `makepkg` |
| `fedora` | `fedora:latest` container | Builds the spec with `rpmbuild` |
| `deb` | ubuntu-24.04 VM | Builds with `dpkg-buildpackage` |
| `gnome` | ubuntu-24.04 VM | Installs the `.deb` and runs `tests/gnome.sh` |
| `release` | ubuntu-latest, tags only | Creates a GitHub Release with the tarball and all three packages |

Every run keeps its packages as artifacts on the run's page under Actions. Each package downloads as the package file itself, not a zip: `peeklock-<version>.tar.gz`, `.pkg.tar.zst`, `.rpm`, `.deb`. The other jobs fetch them by file name. Only `gnome-screenshots` is a zip, because it holds several files. Debug-symbol packages are not built (Arch) or not uploaded (Fedora, Ubuntu).

The `.deb` is built on Ubuntu 24.04, so it installs on 24.04 and newer, but not on 22.04.

### Versions

- On a `v1.2.3` tag, the version is `1.2.3`.
- Otherwise it comes from `git describe`: `1.2.3.r4.gabc1234` means 4 commits after `v1.2.3`. Before the first tag it is `0.0.0.r<commits>.g<hash>`. These sort correctly in pacman, rpm and dpkg.

CI writes this version into the PKGBUILD, the spec and `debian/changelog` before building, and each package passes it to `make VERSION=...`, so `peeklock --version` shows it (a plain `make` uses `git describe`). The versions committed in those files (`0.1.0`) are only used for local builds and don't need bumping for a release.

## Releasing

```sh
git tag -a v0.2.0 -m "peeklock 0.2.0"
git push origin master v0.2.0
```

The `release` job creates the GitHub Release, with notes generated from the commits since the last tag, once the three packages are built and the GNOME test has passed. Don't move or delete a tag once its release is out: people's packages carry that version.

**Licenses:** peeklock is GPL-3.0-or-later (`LICENSE`). The binary also contains code generated from `protocol/blur.xml` (LGPL-2.1-or-later) and `protocol/ext-background-effect-v1.xml` (MIT), so the packages declare `GPL-3.0-or-later AND LGPL-2.1-or-later AND MIT` and ship those files' notices: Arch in `/usr/share/licenses/peeklock/`, Fedora with `%license`, Debian in `debian/copyright`.

## Building packages locally

All three build from a tarball of the last commit, so commit first: uncommitted changes are left out. The commands below use version `0.1.0`, the version committed in the packaging files. Run them from the repo root.

Arch (on Arch):

```sh
git archive --prefix=peeklock-0.1.0/ -o packaging/arch/peeklock-0.1.0.tar.gz HEAD
cd packaging/arch && makepkg -f
```

Fedora and Ubuntu (in podman or docker, from any distro). Make the tarball once:

```sh
mkdir -p dist
git archive --prefix=peeklock-0.1.0/ -o dist/peeklock-0.1.0.tar.gz HEAD
```

```sh
# Fedora: the .rpm ends up in dist/out/x86_64/
podman run --rm -v "$PWD/dist:/dist:Z" -v "$PWD/packaging/fedora:/spec:ro,Z" fedora:latest bash -ec '
  dnf -y install rpm-build gcc make gtk3-devel gtk-layer-shell-devel pam-devel libxkbcommon-devel wayland-devel
  rpmbuild -bb --define "_sourcedir /dist" --define "_rpmdir /dist/out" /spec/peeklock.spec'

# Ubuntu: the .deb ends up in dist/
podman run --rm -v "$PWD/dist:/dist:Z" -w /dist ubuntu:24.04 bash -ec '
  export DEBIAN_FRONTEND=noninteractive
  apt-get update
  apt-get install -y --no-install-recommends build-essential debhelper pkgconf libgtk-3-dev libgtk-layer-shell-dev libpam0g-dev libxkbcommon-dev libwayland-dev libwayland-bin
  tar xzf peeklock-0.1.0.tar.gz && cd peeklock-0.1.0
  cp -r packaging/debian debian && dpkg-buildpackage -b -us -uc'
```

The first Ubuntu build downloads about 300 MB of packages. On a slow mirror that takes several minutes.

## The GNOME test

GNOME doesn't support layer-shell, and it ignores keep-on-top and centring for Wayland windows, so on GNOME peeklock opens its dialog through XWayland, where GNOME honours both. Locking and the password check don't depend on the compositor, but where the dialog shows up and whether unlocking finishes do. Unlocking waits for a fade-out animation, which only advances while GNOME draws the window.

`tests/gnome.sh`, run by the `gnome` job:

1. Starts headless gnome-shell in Ubuntu's session mode (Yaru theme, Ubuntu dock) on a 1280x800 virtual monitor, and opens an ordinary window (zenity). gnome-shell starts in the Activities overview, which also covers a user who locks while the overview is open.
2. `tests/type.py` creates a virtual keyboard through `/dev/uinput`.
3. Starts `peeklock -t 40`. The 40 s auto-unlock is the safety net.
4. The keyboard types a wrong password, waits 5 s, then types the right one.
5. Passes if peeklock closed the overview (it sets gnome-shell's `OverviewActive` to false at startup), was still locked after the wrong password, and exits before the 40 s timeout.

Around that it runs `peeklock --setup` and `peeklock --status` first and checks the GNOME settings it writes (Super+L binding, GNOME's own Super+L unbound, auto-lock off, keyboard layout taken from GNOME's input sources). After unlocking it sets a 16 s screen-blank delay and checks that `peeklock-idle` starts peeklock. Three things can't be tested headless: the session manager inhibit (no gnome-session), the Shift tap peeklock sends on unlock to reset the idle time (headless Mutter doesn't read `/dev/input`), and lock before sleep (no suspend). KDE isn't tested in CI at all.

It saves five screenshots (`0-before.png`, still in the overview, `1-locked.png`, `2-wrong-password.png`, `3-unlocked.png`, `4-idle-locked.png`) and the gnome-shell log in the `gnome-screenshots` artifact. Check those for where the dialog appears and whether it stays above the other window.

**Don't run `tests/gnome.sh` on your own machine.** The virtual keyboard is a real input device, and peeklock grabs every keyboard and mouse, including your real ones. Locally, run it only inside a throwaway VM.

## Changing things

Many facts are written down in several places. When one changes, update all of them:

| Change | Update |
|---|---|
| New build dependency | `arch/PKGBUILD` (`depends`), `fedora/peeklock.spec` (`BuildRequires`), `debian/control` (`Build-Depends`), the `pacman`, `dnf` and `apt-get` lines in `packages.yml`, the dependency list in the top-level README |
| New installed file | `Makefile` `install` target if it's general, otherwise each of: `package()` in the PKGBUILD, `%install` and `%files` in the spec, `override_dh_auto_install` in `debian/rules` |
| PAM setup | `peeklock.pam` and `debian/peeklock.pam` |
| Description | `pkgdesc` (PKGBUILD), `Summary`/`%description` (spec), `Description` (debian/control) |
| New setting | In `peeklock-setup`: its default (`LAYOUT= HOTKEYS=...` line), an `ask` in `--config` and the config file it writes, a `setting` row in `--status`; the top-level README's `--config` paragraph |
| License | `LICENSE`, `license=` (PKGBUILD), `License:`/`%license` (spec), `debian/copyright`, the README's License section |
