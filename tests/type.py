# Virtual keyboard for tests/gnome.sh: types a wrong password, then the right one.
import sys, time
from evdev import UInput, ecodes as e

ui = UInput(name='peeklock-test-kbd')   # default capabilities: every key

def tap(code):
    ui.write(e.EV_KEY, code, 1); ui.syn()
    ui.write(e.EV_KEY, code, 0); ui.syn()
    time.sleep(0.05)

def enter(text):
    for c in text:
        tap(getattr(e, 'KEY_' + c.upper()))
    tap(e.KEY_ENTER)

time.sleep(4)
enter('wrongpw')
time.sleep(5)                     # PAM failure delay is ~2 s
open(sys.argv[2], 'w').close()    # marker: right password sent
enter(sys.argv[1])
time.sleep(60)
