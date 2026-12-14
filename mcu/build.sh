#!/usr/bin/env bash
# Build one program for the FT61F02x with SDCC (single translation unit, it #includes ee.c etc.):
#   ./build.sh blink      -> build/blink.hex (PIC16 encoding) and build/blink.fmd.hex (flash this one)
# Needs sdcc (with the non-free PIC headers) and gputils on PATH.
# If they live somewhere else, point SDCC_ENV to a script that sets PATH etc.
set -euo pipefail
if [[ -n "${SDCC_ENV:-}" ]]; then . "$SDCC_ENV"; fi
command -v sdcc >/dev/null || { echo "sdcc not found (see README: building the firmware)"; exit 1; }
command -v gpasm >/dev/null || { echo "gputils (gpasm/gplink) not found"; exit 1; }
cd "$(dirname "$0")"
name="${1:?program name, e.g. ./build.sh blink}"
mkdir -p build
(cd build && sdcc -mpic14 -p16f684 --use-non-free "../$name.c" 2>&1 | grep -v -e "Message\[1304\]" -e "_cinit" || true)
test -f "build/$name.hex"
python3 - "$name" <<'PY'
import sys
words=set()
base=0
for l in open(f"build/{sys.argv[1]}.hex"):
    b=bytes.fromhex(l.strip()[1:]); n,a,t=b[0],(b[1]<<8)|b[2],b[3]
    if t==4: base=((b[4]<<8)|b[5])<<16
    if t==0:
        for i in range(n):
            ad=base+a+i
            if ad<4096: words.add(ad//2)
print(f"built build/{sys.argv[1]}.hex: {len(words)} words used of 2048")
PY
# FMD chips use a permuted opcode encoding: translate the PIC16 HEX to native FMD encoding.
python3 ../tools/pic2fmd.py "build/$name.hex" "build/$name.fmd.hex"
