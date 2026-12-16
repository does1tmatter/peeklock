#!/bin/bash
# peeklock --setup, lock/unlock and idle-lock smoke test under headless GNOME Shell. Run inside dbus-run-session,
# with peeklock installed, $PW as the current user's password and /dev/uinput writable.
set -u
out=${OUT:-shots}; mkdir -p "$out"
export XDG_RUNTIME_DIR=$(mktemp -d)

# Ubuntu's session mode: Yaru theme and the Ubuntu dock, like a real Ubuntu desktop.
gnome-shell --headless --wayland --virtual-monitor 1280x800 --mode=ubuntu &> "$out/gnome-shell.log" &
for _ in $(seq 60); do [ -S "$XDG_RUNTIME_DIR/wayland-0" ] && break; sleep 0.5; done
export WAYLAND_DISPLAY=wayland-0
sleep 3
# What a real Ubuntu session sets; peeklock uses XWayland on GNOME.
export XDG_CURRENT_DESKTOP=ubuntu:GNOME
export DISPLAY=$(grep -o 'Using public X11 display :[0-9]*' "$out/gnome-shell.log" | grep -o ':[0-9]*$' || echo :0)
export XAUTHORITY=$(ls "$XDG_RUNTIME_DIR"/.mutter-Xwaylandauth.* 2>/dev/null | head -1)
echo "X11 display: $DISPLAY, auth: ${XAUTHORITY:-none}"

fail() { echo "FAIL: $*"; exit 1; }
idletime() { gdbus call --session --dest org.gnome.Mutter.IdleMonitor --object-path /org/gnome/Mutter/IdleMonitor/Core \
  --method org.gnome.Mutter.IdleMonitor.GetIdletime | grep -o '[0-9]*' | tail -1; }

peeklock --setup || fail "peeklock --setup"
grep -q -- '-l us' ~/.local/bin/peeklock-once || fail "keyboard layout not taken from GNOME's input sources"
mk=org.gnome.settings-daemon.plugins.media-keys
kb=$mk.custom-keybinding:/org/gnome/settings-daemon/plugins/media-keys/custom-keybindings/peeklock/
for k in "$mk custom-keybindings" "$kb binding" "$kb command" "$mk screensaver" "org.gnome.desktop.screensaver lock-enabled"; do
  echo "$k = $(gsettings get $k)"
done
[[ $(gsettings get $mk custom-keybindings) == *peeklock* ]] || fail "Super+L binding not added"
[ "$(gsettings get $kb binding)" = "'<Super>l'" ] || fail "Super+L binding not set"
[ "$(gsettings get $mk screensaver)" = "@as []" ] || fail "GNOME's own Super+L still bound"
[ "$(gsettings get org.gnome.desktop.screensaver lock-enabled)" = false ] || fail "GNOME auto-lock still on"
pgrep -f peeklock-idle >/dev/null || fail "idle watcher not running"

zenity --info --text 'an ordinary app window' &   # peeklock should stay visible above this
sleep 2
gnome-screenshot -f "$out/0-before.png"         # gnome-shell starts in the Activities overview

marker=$(mktemp -u)
python3 "$(dirname "$0")/type.py" "$PW" "$marker" &
sleep 1
sudo chmod a+r /dev/input/event*                # instead of the input group
peeklock --status || fail "peeklock --status"

start=$(date +%s)
peeklock -t 40 &
pid=$!
sleep 3;  gnome-screenshot -f "$out/1-locked.png"
overview=$(gdbus call --session --dest org.gnome.Shell --object-path /org/gnome/Shell \
  --method org.freedesktop.DBus.Properties.Get org.gnome.Shell OverviewActive)
echo "overview while locked: $overview"
sleep 4;  gnome-screenshot -f "$out/2-wrong-password.png"   # PAM rejects it ~5 s after start
wait $pid
took=$(( $(date +%s) - start ))
gnome-screenshot -f "$out/3-unlocked.png"


[ -e "$marker" ] || fail "unlocked before the right password was typed"
[[ $overview == *true* ]] && fail "peeklock left the Activities overview open"
[ $took -lt 40 ] || fail "right password did not unlock (auto-unlock timeout hit)"
echo "PASS: unlocked after ${took}s"

# Idle lock: with a 16 s screen-blank delay, peeklock-idle should lock after 6 s idle.
gsettings set org.gnome.desktop.session idle-delay 16
for _ in $(seq 25); do pgrep -x peeklock >/dev/null && break; sleep 1; done
pgrep -x peeklock >/dev/null || fail "idle lock did not start peeklock"
sleep 2; gnome-screenshot -f "$out/4-idle-locked.png"
pkill -x peeklock
echo "PASS: idle lock started peeklock at $(idletime) ms idle"
