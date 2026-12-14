# simple guide: flash a YonAnn locker lock (or any FT61F023) with an ESP32

for people who aren't into electronics. step by step, about 20 minutes the first time, then about a minute per lock. if something is unclear, ask in [issues](https://github.com/TeaFaris/fmd-ft61f02x-programmer/issues/new/choose), I'll help.

[по-русски](GUIDE.ru.md) | [detailed version](README.md)

## what you need

- an **ESP32-S3 DevKit** (a colored LED on it) or a classic **ESP32 DevKit** (ESP32-WROOM-32). a few dollars on AliExpress
- a USB cable that carries data (some cables only charge)
- 4 dupont wires, **male to female** (the male end goes into the hole in the lock board, the female end onto the ESP pin)
- a computer with Chrome or Edge, only to flash the ESP once
- for the lock: a screwdriver, the master card, one wristband

## step 1. flash the ESP (once)

1. open [releases](https://github.com/TeaFaris/fmd-ft61f02x-programmer/releases/latest) and download:
   - `fmd-programmer-esp32s3.bin` for an ESP32-S3
   - `fmd-programmer-esp32.bin` for a classic ESP32
2. plug the ESP into the computer. ESP32-S3 with two USB ports: use the one marked **COM** or **UART**, not **USB**
3. open [espressif.github.io/esptool-js](https://espressif.github.io/esptool-js/) in Chrome or Edge
4. click **Connect**, pick the port (CH343, CP2102 or "USB Serial"), OK
   - doesn't connect: hold **BOOT** on the ESP, press and release **RST**, release BOOT, click Connect again
   - no port in the list on Windows: install the driver for the USB chip of your board (CH343 or CP210x)
5. under Program: **Flash Address `0x0`**, choose the .bin file, click **Program**. wait until it's done
6. press **RST** on the ESP. that's it, the ESP is a programmer now

## step 2. open the lock

1. **take the batteries out.** always, before you connect anything. the ESP powers the board itself
2. unscrew the back cover and find the main board
3. find the column of 5 holes, L1 at the top, L5 at the bottom. pictures: [YA-ID002](docs/images/ya-id002-isp-holes.jpg), [V2.0](docs/images/v2-isp-holes.jpg)

## step 3. connect 4 wires

| hole in the lock | ESP32-S3 | classic ESP32 |
|---|---|---|
| **L5** | GPIO**4** and GPIO**7** (two wires into the same hole) | D**33** and D**32** (two wires into the same hole) |
| **L4** | **GND** | **GND** |
| **L1** | GPIO**5** | D**25** |
| **L2** | GPIO**6** | D**26** |
| L3 | nothing | nothing |

the pin names are printed next to the pins on the ESP board. the wires must really touch the inside of the holes: bend them a little so they press against the side, or solder a 5 pin header into the holes once. a bad contact is the most common problem.

## step 4. press BOOT

press the **BOOT** button on the ESP once (the ESP is powered from USB: a computer, a phone charger or a power bank, all fine). the ESP does everything by itself, it takes about 40 seconds. the lock beeps at the end.

| ESP LED | what it means |
|---|---|
| blue (classic ESP32: fast blinking) | working, wait |
| **green** steady | done, YA-ID002 board |
| **cyan** steady (classic ESP32: steady) | done, V2.0 board |
| red, flashes again and again | something's wrong. count the flashes: 1 = no contact (check the wires), 4 = batteries are in, 5 = unknown board. 2 or 3 = press BOOT again |

the full table is [here](docs/yonann-lock.md#flashing).

**careful:** BOOT = "erase the factory firmware and put mine in". the factory firmware can't be saved, it's gone after this. don't press BOOT with a lock you don't want to change.

## step 5. close it up

1. pull the wires out
2. put the batteries in: the LED flashes 5 times quickly, the lock plays a tune, the latch opens
3. **learn the master card:** hold the small square button on the board for about 1 second until the LED stays on, release it, touch the master card to the lock: 3 short beeps
4. **test:** wristband (closes, 1 long beep), the same wristband (opens, 2 short), wristband again (closes), master card (opens, 3 short)
5. screw the cover back on. next lock

how the lock works now: [docs/yonann-lock.md](docs/yonann-lock.md#what-public-mode-does)

## not a lock, your own chip with your own HEX

1. install Python 3 from [python.org](https://www.python.org/downloads/) (on Windows tick **Add python.exe to PATH**)
2. download this repo: green **Code** button, **Download ZIP**, unzip it
3. open a terminal in that folder and type:
   ```
   pip install pyserial
   ```
4. connect the chip like in step 3: chip pin 1 (VDD) where L5 goes, pin 16 (GND) to GND, pin 15 (ISPCLK) where L1 goes, pin 14 (ISPDAT) where L2 goes. the board must have no other power
5. check that the chip answers (this changes nothing):
   ```
   python tools/fmdflash.py --info
   ```
6. flash:
   ```
   python tools/fmdflash.py --hex your.hex
   ```
   if the chip is protected it asks you to type `YES`, the old program on it gets erased. at the end: `PROGRAM OK`

on Linux and macOS it's `python3` instead of `python`. Linux: if the port doesn't open, add yourself to the `dialout` group (`uucp` on Arch) and log in again.

## it didn't work

look at the [troubleshooting table](docs/yonann-lock.md#if-something-goes-wrong). still stuck: open an [issue](https://github.com/TeaFaris/fmd-ft61f02x-programmer/issues/new/choose), write what you did and what the LED or the program showed.
