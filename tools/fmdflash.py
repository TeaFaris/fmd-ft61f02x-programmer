#!/usr/bin/env python3
"""Program an FMD FT61F02x (FT61F023 etc.) through the ESP32 programmer (esp32/ in this repo).

  python3 tools/fmdflash.py --info                 # read only: is the chip there, is it protected
  python3 tools/fmdflash.py --hex my.hex           # program any HEX (asks before erasing a protected chip)
  python3 tools/fmdflash.py                        # YonAnn locker lock: detect the board, flash public mode
  python3 tools/fmdflash.py --yes ...              # no question
  python3 tools/fmdflash.py --port COM5 ...        # pick the serial port (default: auto)

Steps: ESP alive? -> read the chip (entry, UCFG, FCFG) -> save a backup log in backups/
-> if the chip is protected / has another config: erase UCFG + PROM and write the config below (the chip's
own words 4..11 are kept) -> (lock mode only) detect the board type with the probe image
-> program -> verify. The ESP powers the chip: nothing else may power it (batteries OUT).

The HEX is a normal Intel HEX with FMD-encoded words (FMD IDE output, or SDCC + tools/pic2fmd.py).
Config records in the HEX (address >= 0x2000) are ignored: the config is the one below.
Needs pyserial:  pip install pyserial
"""
import os, sys, time, struct, re, datetime

try:
    import serial
    import serial.tools.list_ports
except ImportError:
    sys.exit('needs pyserial:  pip install pyserial')

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HEX_YA = os.path.join(ROOT, 'firmware', 'yonann-public-YA-ID002-v1.1.hex')
HEX_V2 = os.path.join(ROOT, 'firmware', 'yonann-public-V2.0-v1.0.hex')
# UCFG words 0..3 written when unprotecting. Must match UCFG_TARGET in esp32/src/main.cpp.
#   00C4: internal RC oscillator (PA4/PA5 are I/O), WDT off (software can enable it), MCLR off,
#         code protection off, data protection off
#   01FB: checksum check off, LVR off      0CF3 / 08FF: as the factory default
UCFG_TARGET = [0x00C4, 0x01FB, 0x0CF3, 0x08FF]
KNOWN_USB = {0x303A, 0x1A86, 0x10C4, 0x0403}   # Espressif, WCH (CH340/CH343), Silicon Labs (CP210x), FTDI


def find_port():
    usb = [p for p in serial.tools.list_ports.comports() if p.vid is not None]
    good = [p.device for p in usb if p.vid in KNOWN_USB] or [p.device for p in usb]
    if len(good) == 1:
        return good[0]
    if not good:
        die('no USB serial port found. ESP plugged in? cable carries data? driver (CH343 / CP210x) installed?')
    die(f'more than one serial port ({", ".join(good)}), pick one with --port PORT')


class Esp:
    def __init__(self, port):
        s = serial.Serial()
        s.port, s.baudrate, s.timeout = port, 115200, 0.05
        s.dtr = False   # DTR/RTS low: no reset on boards with auto-reset
        s.rts = False
        try:
            s.open()
        except serial.SerialException as e:
            die(f'cannot open {port}: {e}')
        self.s = s
        self.buf = b''

    def read(self, secs, until=None, echo=False):
        end = time.time() + secs
        start = len(self.buf)
        while time.time() < end:
            d = self.s.read(self.s.in_waiting or 1)
            if not d:
                continue
            d = d.replace(b'\x00', b'')
            self.buf += d
            if echo:
                sys.stdout.write(d.decode('utf-8', 'replace')); sys.stdout.flush()
            if until and any(u.encode() in self.buf[start:] for u in until):
                break
        return self.buf[start:].decode('utf-8', 'replace')

    def cmd(self, c, secs, until=None, echo=False):
        self.read(0.2)
        self.s.write(c.encode())
        return self.read(secs, until, echo)

    def write(self, data):
        for i in range(0, len(data), 256):
            self.s.write(data[i:i + 256])
            self.s.flush()
            time.sleep(0.03)


def words(line):
    return [int(x, 16) for x in re.findall(r'\b[0-9A-F]{4}\b', line)]


def load_hex(path):
    mem, base = {}, 0
    for line in open(path):
        line = line.strip()
        if not line.startswith(':'):
            continue
        b = bytes.fromhex(line[1:]); n, a, t = b[0], (b[1] << 8) | b[2], b[3]
        if t == 4: base = ((b[4] << 8) | b[5]) << 16
        elif t == 0:
            for i in range(n): mem[base + a + i] = b[4 + i]
        elif t == 1: break
    img = [0x3FFF] * 2048
    for w in range(2048):
        if 2 * w in mem or 2 * w + 1 in mem:
            img[w] = ((mem.get(2 * w + 1, 0x3F) << 8) | mem.get(2 * w, 0xFF)) & 0x3FFF
    return img


def die(msg):
    print('\n!!! ' + msg)
    sys.exit(1)


def arg(args, name):
    if name in args:
        i = args.index(name)
        if i + 1 >= len(args):
            die(f'{name} needs a value')
        return args[i + 1]
    return None


def main():
    args = sys.argv[1:]
    if '-h' in args or '--help' in args:
        print(__doc__); return
    yes = '--yes' in args
    info = '--info' in args
    hexfile = arg(args, '--hex')
    port = arg(args, '--port') or os.environ.get('PORT') or find_port()
    if not info:
        for h in ([hexfile] if hexfile else [HEX_YA, HEX_V2]):
            if not os.path.exists(h):
                die(f'no firmware image {h}')
        print(f'firmware: {hexfile}' if hexfile else 'firmware: YonAnn lock, chosen after board detection (YA-ID002 / V2.0)')

    esp = Esp(port)
    # 1. ESP alive and not in battery mode
    out = esp.cmd('p', 2)
    if 'VDD' in out and 'params' not in out:
        die('ESP is in BATTERY MODE (it saw external power on VDD). Remove the batteries / other supply, '
            'then run:  python3 tools/esp_cmd.py q 30')
    if 'params' not in out:
        die(f'ESP on {port} does not answer. Check the USB cable, press RST on the ESP and try again.')
    print(f'1/5 ESP ok on {port}')

    # 2. read the chip (checked entry)
    out = esp.cmd('D', 25, until=['FCFG29', 'could not enter'])
    if 'could not enter' in out:
        out = esp.cmd('D', 25, until=['FCFG29', 'could not enter'])   # first entry after ESP reset may fail
    if 'could not enter' in out or 'FCFG29' not in out:
        die('cannot enter programming mode. Other power removed? Wires CLK, DAT, GND, VDD firm?')
    ucfg = words([l for l in out.splitlines() if 'UCFG' in l][0])[:12]
    protected = not (ucfg[0] & 0x40)
    print('2/5 chip found. UCFG:', ' '.join('%04X' % w for w in ucfg))
    print('    code protection:', 'ON (PROM reads back as data | 0F9F)' if protected else 'off')

    # 3. backup log (full identify dump)
    full = esp.cmd('i', 40, until=['FCFG2A'])
    os.makedirs(os.path.join(ROOT, 'backups'), exist_ok=True)
    stamp = datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    logpath = os.path.join(ROOT, 'backups', f'chip-{stamp}.txt')
    with open(logpath, 'w') as f:
        f.write(f'chip read {stamp}\nfirmware {hexfile or ("info only" if info else "auto")}\n\n--- before ---\n{out}\n{full}\n')
    print(f'3/5 backup of the config saved: {logpath}')
    if info:
        print('\n' + out.strip())
        return

    # 4. unprotect (erase the old program) if needed
    if ucfg[:4] == UCFG_TARGET:
        print('4/5 chip already has this config (flashed before): no erase needed')
    else:
        print('\n*** The program on this chip will be ERASED forever (a protected chip cannot be read, no copy exists).')
        if not yes:
            if input('    Type YES to continue: ').strip() != 'YES':
                die('cancelled, nothing changed')
        esp.cmd('F', 1, until=['ARMED'])
        out = esp.cmd('H', 40, until=['after UCFG erase+rewrite', 'refusing'], echo=False)
        out += esp.read(5, until=['UCFG      '])
        if 'refusing' in out:
            die('ESP refused the UCFG rewrite:\n' + out)
        lines = [l for l in out.splitlines() if l.strip().startswith('UCFG ') and 'now' not in l]
        if not lines:
            die('no UCFG read-back after rewrite:\n' + out)
        new = words(lines[-1])[:12]
        if new[:4] != UCFG_TARGET or new[4:12] != ucfg[4:12]:
            die('UCFG read-back mismatch! got ' + ' '.join('%04X' % w for w in new) +
                '\n    DO NOT power the board. Run the tool again; if it repeats, stop and look at the log.')
        print('4/5 unprotected, UCFG =', ' '.join('%04X' % w for w in new))

    # 4b. YonAnn lock: board type -> image
    if not hexfile:
        out = esp.cmd('#', 30, until=['BOARD: '])
        out += esp.read(1)
        line = next((l for l in out.splitlines() if l.startswith('BOARD: ')), 'BOARD: (no answer)')
        probe = next((l for l in out.splitlines() if l.startswith('probe: ')), '')
        with open(logpath, 'a') as f:
            f.write('\n--- board detection ---\n' + out + '\n')
        if line.startswith('BOARD: YA-ID002'):
            hexfile = HEX_YA
        elif line.startswith('BOARD: V2.0'):
            hexfile = HEX_V2
        else:
            die(f'board type not recognised: {line}\n    {probe}\n'
                '    Front panel unplugged? Wires firm? (the chip now holds only the probe image; run again)')
        print(f'   {line}  ->  {os.path.basename(hexfile)}')
    img = load_hex(hexfile)

    # 5. program + verify
    data = b''.join(struct.pack('<H', w) for w in img)
    tail = struct.pack('<H', sum(data) & 0xFFFF)
    esp.read(0.3)
    esp.s.write(b'P')
    if 'READY' not in esp.read(3, until=['READY']):
        die('ESP did not answer READY for programming')
    esp.write(data + tail)
    out = esp.read(90, until=['PROGRAM OK', 'PROGRAM FAIL'])
    if 'PROGRAM OK' not in out:
        if 'no entry' in out:   # retry once
            esp.s.write(b'P')
            if 'READY' in esp.read(3, until=['READY']):
                esp.write(data + tail)
                out = esp.read(90, until=['PROGRAM OK', 'PROGRAM FAIL'])
        if 'PROGRAM OK' not in out:
            die('programming failed:\n' + out)
    with open(logpath, 'a') as f:
        f.write('\n--- programming ---\n' + out + '\n')
    print('5/5 programmed and verified: PROGRAM OK')
    if hexfile in (HEX_YA, HEX_V2):
        print('\nDONE. Disconnect the ESP wires, insert batteries, learn the master card (button), test a bracelet.')
    else:
        print('\nDONE. Disconnect the ESP wires (or keep CLK low) and power the board normally.')


main()
