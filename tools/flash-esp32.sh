#!/usr/bin/env bash
# Flash the programmer firmware to the ESP after `pio run` (Linux/macOS helper; on any OS you can also just run
# `pio run -e esp32s3 -t upload` or flash the release .bin from the browser, see GUIDE.md).
#   ESP32-S3 (CH343 USB, /dev/ttyACM0): no working auto-reset. If our firmware runs, command B reboots it
#            into download mode; otherwise hold BOOT, tap RST, release BOOT first.
#   classic ESP32 (CP2102, /dev/ttyUSB0): normal DTR/RTS auto-reset, nothing to press.
# usage: tools/flash-esp32.sh [--erase]      (env PORT=/dev/ttyX and BOARD=esp32s3|esp32dev override)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
port="${PORT:-}"
if [[ -z "$port" ]]; then if [[ -e /dev/ttyACM0 ]]; then port=/dev/ttyACM0; else port=/dev/ttyUSB0; fi; fi
board="${BOARD:-}"
if [[ -z "$board" ]]; then if [[ "$port" == *ttyUSB* ]]; then board=esp32dev; else board=esp32s3; fi; fi
b="$here/../esp32/.pio/build/$board"
app0="$HOME/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin"
echo "board $board on $port"
if [[ "$board" == esp32s3 ]]; then
  PORT="$port" python3 "$here/esp_cmd.py" B 0.3 >/dev/null 2>&1 || true
  sleep 0.5
  if [[ "${1:-}" == "--erase" ]]; then esptool --chip esp32s3 --port "$port" --before no-reset --after no-reset erase-flash; fi
  esptool --chip esp32s3 --port "$port" --baud 460800 --before no-reset --after hard-reset write-flash \
    0x0 "$b/bootloader.bin" 0x8000 "$b/partitions.bin" 0xe000 "$app0" 0x10000 "$b/firmware.bin"
else
  if [[ "${1:-}" == "--erase" ]]; then esptool --chip esp32 --port "$port" erase-flash; fi
  esptool --chip esp32 --port "$port" --baud 921600 --before default-reset --after hard-reset write-flash \
    0x1000 "$b/bootloader.bin" 0x8000 "$b/partitions.bin" 0xe000 "$app0" 0x10000 "$b/firmware.bin"
fi
