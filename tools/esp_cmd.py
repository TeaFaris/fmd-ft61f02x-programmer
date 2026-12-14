#!/usr/bin/env python3
"""Send single-letter commands to the ESP32 programmer and print what it answers.

  python3 tools/esp_cmd.py D 5            # read the chip, listen 5 s
  python3 tools/esp_cmd.py h 1            # list of commands
  python3 tools/esp_cmd.py B 0.3          # reboot the ESP into download mode
  python3 tools/esp_cmd.py --reset p 3    # reset the ESP first (boards with DTR/RTS auto-reset)
  python3 tools/esp_cmd.py --port COM5 D 5

Each letter of CMDS is sent, then the output is shown for SECONDS (default 3).
Any serial monitor at 115200 does the same (PlatformIO monitor, Arduino IDE, PuTTY).
Needs pyserial:  pip install pyserial
"""
import os, sys, time

try:
    import serial
    import serial.tools.list_ports
except ImportError:
    sys.exit('needs pyserial:  pip install pyserial')

KNOWN_USB = {0x303A, 0x1A86, 0x10C4, 0x0403}   # Espressif, WCH (CH340/CH343), Silicon Labs (CP210x), FTDI

args = sys.argv[1:]
if not args or args[0] in ('-h', '--help'):
    sys.exit(__doc__)
reset = '--reset' in args
args = [a for a in args if a != '--reset']
port = os.environ.get('PORT')
if '--port' in args:
    i = args.index('--port'); port = args[i + 1]; del args[i:i + 2]
cmds = args[0] if args else ''
secs = float(args[1]) if len(args) > 1 else 3

if not port:
    usb = [p for p in serial.tools.list_ports.comports() if p.vid is not None]
    good = [p.device for p in usb if p.vid in KNOWN_USB] or [p.device for p in usb]
    if len(good) != 1:
        sys.exit('no USB serial port found, is the ESP plugged in?' if not good else
                 'more than one serial port (%s), pick one with --port PORT' % ', '.join(good))
    port = good[0]

s = serial.Serial()
s.port, s.baudrate, s.timeout = port, 115200, 0.05
s.dtr = False
s.rts = False
s.open()
if reset:   # EN low via RTS, then release: same as pressing RST
    s.dtr = False; s.rts = True; time.sleep(0.15); s.rts = False; time.sleep(0.8)


def pump(t):
    end = time.time() + t
    while time.time() < end:
        d = s.read(s.in_waiting or 1)
        if d:
            sys.stdout.write(d.replace(b'\x00', b'').decode('utf-8', 'replace')); sys.stdout.flush()


pump(0.5)
for c in cmds:
    s.write(c.encode()); pump(secs)
s.close()
