#!/bin/sh
# Make peeklock the lock screen on KDE Plasma (Wayland):
#   Meta+L and Meta+Shift+Q start peeklock, and so does IDLE seconds without input (swayidle).
#   KDE's own lock screen is unbound and no longer locks on idle or on resume from sleep.
# Needs swayidle installed. Hotkey changes take effect at next login.
set -e
ARGS=${ARGS:-"-p 20 -L 5"}
IDLE=${IDLE:-300}

command -v swayidle >/dev/null || { echo "install swayidle first" >&2; exit 1; }

bin=$HOME/.local/bin
mkdir -p "$bin" "$HOME/.local/share/applications" "$HOME/.config/autostart"

# One instance only: a second one can't grab the devices and would show a second dialog.
cat > "$bin/peeklock-once" <<EOS
#!/bin/sh
pgrep -x peeklock >/dev/null || exec peeklock $ARGS
EOS
chmod +x "$bin/peeklock-once"

cat > "$HOME/.local/share/applications/net.local.peeklock.desktop" <<EOS
[Desktop Entry]
Type=Application
Name=Lock screen
Exec=$bin/peeklock-once
NoDisplay=true
StartupNotify=false
X-KDE-GlobalAccel-CommandShortcut=true
EOS

cat > "$HOME/.config/autostart/swayidle-peeklock.desktop" <<EOS
[Desktop Entry]
Type=Application
Name=swayidle (peeklock)
Exec=swayidle timeout $IDLE $bin/peeklock-once
X-KDE-autostart-phase=2
EOS

cp -n "$HOME/.config/kglobalshortcutsrc" "$HOME/.config/kglobalshortcutsrc.bak-peeklock" 2>/dev/null || true
cp -n "$HOME/.config/kscreenlockerrc" "$HOME/.config/kscreenlockerrc.bak-peeklock" 2>/dev/null || true

kwriteconfig6 --file kscreenlockerrc --group Daemon --key Autolock false
kwriteconfig6 --file kscreenlockerrc --group Daemon --key LockOnResume false
kwriteconfig6 --file kglobalshortcutsrc --group ksmserver --key "Lock Session" "none,Screensaver	Meta+L,Lock Session"
kwriteconfig6 --file kglobalshortcutsrc --group services --group net.local.peeklock.desktop --key _launch "Meta+L	Meta+Shift+Q"

# Start swayidle now rather than at next login.
systemctl --user daemon-reload
systemctl --user restart 'app-swayidle\x2dpeeklock@autostart.service'

echo "done; log out and back in for the hotkeys"
