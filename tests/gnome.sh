#!/bin/bash
# Lock/unlock smoke test under headless GNOME Shell. Run inside dbus-run-session,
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

zenity --info --text 'an ordinary app window' &   # peeklock should stay visible above this
sleep 2
gnome-screenshot -f "$out/0-before.png"         # gnome-shell starts in the Activities overview

marker=$(mktemp -u)
python3 "$(dirname "$0")/type.py" "$PW" "$marker" &
sleep 1
sudo chmod a+r /dev/input/event*                # instead of the input group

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

if [ ! -e "$marker" ]; then echo "FAIL: unlocked before the right password was typed"; exit 1; fi
if [[ $overview == *true* ]]; then echo "FAIL: peeklock left the Activities overview open"; exit 1; fi
if [ $took -ge 40 ]; then echo "FAIL: right password did not unlock (auto-unlock timeout hit)"; exit 1; fi
echo "PASS: unlocked after ${took}s"
