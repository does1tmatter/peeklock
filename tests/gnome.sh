#!/bin/bash
# Lock/unlock smoke test under headless GNOME Shell. Run inside dbus-run-session,
# with peeklock installed, $PW as the current user's password and /dev/uinput writable.
set -u
out=${OUT:-shots}; mkdir -p "$out"
export XDG_RUNTIME_DIR=$(mktemp -d)

# Test extension that leaves the Activities overview gnome-shell starts in.
ext=~/.local/share/gnome-shell/extensions
mkdir -p "$ext" && cp -r "$(dirname "$0")/hide-overview@peeklock.test" "$ext/"

# Ubuntu's session mode: Yaru theme and the Ubuntu dock, like a real Ubuntu desktop.
gnome-shell --headless --wayland --virtual-monitor 1280x800 --mode=ubuntu &> "$out/gnome-shell.log" &
for _ in $(seq 60); do [ -S "$XDG_RUNTIME_DIR/wayland-0" ] && break; sleep 0.5; done
export WAYLAND_DISPLAY=wayland-0
sleep 3
gnome-extensions enable hide-overview@peeklock.test
sleep 2

zenity --info --text 'an ordinary app window' &   # peeklock should stay visible above this
sleep 2
gnome-screenshot -f "$out/0-desktop.png"

marker=$(mktemp -u)
python3 "$(dirname "$0")/type.py" "$PW" "$marker" &
sleep 1
sudo chmod a+r /dev/input/event*                # instead of the input group

start=$(date +%s)
peeklock -t 40 &
pid=$!
sleep 3;  gnome-screenshot -f "$out/1-locked.png"
sleep 5;  gnome-screenshot -f "$out/2-wrong-password.png"
wait $pid
took=$(( $(date +%s) - start ))
gnome-screenshot -f "$out/3-unlocked.png"

if [ ! -e "$marker" ]; then echo "FAIL: unlocked before the right password was typed"; exit 1; fi
if [ $took -ge 40 ]; then echo "FAIL: right password did not unlock (auto-unlock timeout hit)"; exit 1; fi
echo "PASS: unlocked after ${took}s"
