#!/usr/bin/env python3
"""Translate a PIC16 (14-bit midrange) Intel HEX into FMD FT6xFxx native instruction encoding.

FMD chips use PIC16 mnemonics but a permuted binary encoding. The table was recovered
by aligning FMD's own example listings (.lst, PIC codes) with their HEX output (FMD codes), plus
opcode frequency matching on FMD assembly examples (CLRWDT, DECFSZ, IORLW).
Unknown/unsupported here: CLRW, OPTION, TRIS (the tool refuses them). SUBLW = 0x28xx verified on chip.
usage: pic2fmd.py in.hex out.hex"""
import sys

BYTE_OP = {0x2: 0xC, 0x3: 0xD, 0x4: 0x3, 0x5: 0x2, 0x6: 0x4, 0x7: 0xB, 0x8: 0x8, 0x9: 0xF,
           0xA: 0x9, 0xB: 0xE, 0xC: 0x6, 0xD: 0x5, 0xE: 0x7, 0xF: 0xA}
BIT_OP = {0: 0, 1: 2, 2: 1, 3: 3}          # BCF, BSF->10, BTFSC->01, BTFSS
LIT_OP = {0x30: 0x2A, 0x31: 0x2A, 0x32: 0x2A, 0x33: 0x2A,   # MOVLW
          0x34: 0x21, 0x35: 0x21, 0x36: 0x21, 0x37: 0x21,   # RETLW
          0x38: 0x25, 0x39: 0x24, 0x3A: 0x26,               # IORLW, ANDLW, XORLW
          0x3C: 0x28, 0x3D: 0x28,                           # SUBLW (verified on chip 2026-11-24)
          0x3E: 0x27, 0x3F: 0x27}                           # ADDLW
MISC = {0x0000: 0x0000, 0x0064: 0x0001, 0x0063: 0x0002, 0x0008: 0x0004, 0x0009: 0x0009}

def conv(w, addr):
    top = w >> 12
    if top == 0:
        n, d, f = (w >> 8) & 0xF, (w >> 7) & 1, w & 0x7F
        if n == 0:
            if d: return 0x0180 | f                          # MOVWF
            if w in MISC: return MISC[w]
            raise ValueError(f"@{addr:03X}: unsupported misc opcode {w:04X} (OPTION/TRIS?)")
        if n == 1:
            if d: return 0x0100 | f                          # CLRF
            raise ValueError(f"@{addr:03X}: CLRW ({w:04X}) has no known FMD encoding")
        return (BYTE_OP[n] << 8) | (d << 7) | f
    if top == 1:
        return 0x1000 | (BIT_OP[(w >> 10) & 3] << 10) | (w & 0x3FF)
    if top == 2:
        return 0x3000 | (w & 0xFFF)                          # CALL 0x2000->0x3000, GOTO 0x2800->0x3800
    hi = w >> 8
    if hi in LIT_OP:
        return (LIT_OP[hi] << 8) | (w & 0xFF)
    raise ValueError(f"@{addr:03X}: unsupported literal opcode {w:04X}")

def main():
    src, dst = sys.argv[1], sys.argv[2]
    mem, base = {}, 0
    for line in open(src):
        line = line.strip()
        if not line.startswith(':'): continue
        b = bytes.fromhex(line[1:]); n, a, t = b[0], (b[1] << 8) | b[2], b[3]
        if t == 4: base = ((b[4] << 8) | b[5]) << 16
        elif t == 0:
            for i in range(n): mem[base + a + i] = b[4 + i]
        elif t == 1: break
    out_mem = {}
    words = 0
    for w in range(2048):
        if 2 * w in mem or 2 * w + 1 in mem:
            pic = ((mem.get(2 * w + 1, 0x3F) << 8) | mem.get(2 * w, 0xFF)) & 0x3FFF
            fmd = conv(pic, w)
            out_mem[2 * w], out_mem[2 * w + 1] = fmd & 0xFF, fmd >> 8
            words += 1
    lines = [':020000040000FA']
    addrs = sorted(out_mem)
    i = 0
    while i < len(addrs):
        start = addrs[i]; chunk = [out_mem[start]]; j = i + 1
        while j < len(addrs) and addrs[j] == start + len(chunk) and len(chunk) < 16:
            chunk.append(out_mem[addrs[j]]); j += 1
        rec = bytes([len(chunk), (start >> 8) & 0xFF, start & 0xFF, 0]) + bytes(chunk)
        lines.append(':' + rec.hex().upper() + '%02X' % ((-sum(rec)) & 0xFF))
        i = j
    lines.append(':00000001FF')
    open(dst, 'w').write('\n'.join(lines) + '\n')
    print(f"pic2fmd: {words} words translated -> {dst}")

if __name__ == '__main__':
    main()
