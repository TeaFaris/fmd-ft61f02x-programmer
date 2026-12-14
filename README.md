# Program an FMD FT61F023 / FT61F02x with an ESP32, no FMD-Link needed. How I reflashed my locker locks

[Русская версия](README.ru.md) | **not into electronics? [simple step by step guide](GUIDE.md)** | [中文简介](#中文简介)

so I had a pile of YonAnn RFID locker locks, the cheap Chinese cabinet locks you open with a wristband. they only did "personal mode", every lock married one wristband forever. I needed "public mode": any wristband closes a free locker, the same one opens it. the factory said "contact customer service". the brain of the lock was a 16 pin chip with the marking sanded off.

it turned out to be an **FMD FT61F023** (Fremont Micro Devices, 辉芒微). FMD has its own programmer for it (FMD-Link, FMD Writer, Windows only) and the protocol isn't public. so I decoded it and made an ESP32 do the job. 4 wires, no VPP, no extra parts. the ESP reads the chip, removes the read protection, writes your HEX and verifies every word.

what's in here:

- **ESP32 programmer** for FMD FT61F02x (ESP32-S3 or a classic ESP32 DevKit), ready .bin you can flash from the browser
- **`fmdflash.py`**, sends any HEX to it, Windows / Linux / macOS
- **free toolchain** for C on these chips: SDCC + a small translator, because FMD shuffled the PIC16 opcodes
- **public mode firmware for YonAnn locks**, both board versions, with the source. flashes with one button press, no PC

## is this your chip?

- **FMD FT61F023** (SOP-16 / DIP-16), or another FT61F02x: FT61F020, FT61F021A/B, FT61F022A/B, FT61F02F. FMD's own programmer uses one algorithm for all of them. I tested FT61F023
- marking sanded off, but VDD is pin 1, GND pin 16, and pins 15 / 14 go to some test holes: that's FT61F023 (PA0 = ISPCLK, PA1 = ISPDAT)
- ST-Link sees nothing (it's not ARM), PIC programmers see nothing, no UART output
- the chip answers but reads back nonsense where only a few bits ever change: that's the read protection, a protected FT61F02x reads as `data | 0x0F9F`
- you have a **YonAnn / Yaoan locker lock** (gym, sauna, pool, spa) with a `YA-ID002` or `V2.0` board and want public mode: [docs/yonann-lock.md](docs/yonann-lock.md)

## photos and markings

<p>
<img src="docs/images/lock-inside.jpg" width="38%" alt="YonAnn RFID locker lock opened from the back, main board YA ID002 20240715">
<img src="docs/images/ya-id002-chips.jpg" width="58%" alt="YonAnn YA-ID002 board: FT61F023 with sanded marking, Ci522 reader, TC118AH motor driver">
</p>

<p>
<img src="docs/images/ya-id002-isp-holes.jpg" width="48%" alt="YA-ID002 lock board, FT61F023 programming holes L1-L5">
<img src="docs/images/v2-isp-holes.jpg" width="48%" alt="YonAnn V2.0 lock board, FT61F023 programming holes L1-L5">
</p>

<p>
<img src="docs/images/front-panel-board.jpg" width="38%" alt="YonAnn front panel board MODEL YA-SA005/015/H1">
<img src="docs/images/front-panel-antenna.jpg" width="58%" alt="YonAnn front panel board with micro-USB and antenna coil">
</p>

| what | marking |
|---|---|
| MCU, SOP-16 | sanded off. it's an FMD **FT61F023** |
| main board, blue | `YA-ID002`, date `2024...`, has the Ci522 reader |
| main board, green, front side | `V2.0`, `2025/04/9`, no reader chip |
| main board, back side (both kinds) | `YA ID002 20240715`. so to tell them apart look at the front |
| RFID reader on the blue board, QFN-16 | `Ci522 A15A82` (13.56 MHz, MFRC522 clone, VersionReg `0x92`) |
| crystal next to it | `27.120 MHz` |
| motor driver, SOP-8 | `TC118AH CS1N23.1` |
| front panel board (antenna, LED, micro-USB) | `MODEL:YA-SA005/015/H1`, `DATE:2023-03-15` |

the micro-USB on the front panel is only emergency power for dead batteries, no data. pinouts of both boards: [docs/yonann-lock.md](docs/yonann-lock.md#pinout).

## tl;dr

FT61F02x programming: 4 wires (VDD, GND, ISPCLK, ISPDAT), bits LSB first, power on, send the key `0x1CA3`, then 5-bit commands. the code protection is bit 6 of the first config word. erasing the config area clears it together with the program, then it's a normal blank chip. full command set, sequences and timings: [docs/how-it-works.md](docs/how-it-works.md).

the CPU is PIC16 (same instructions, same registers as PIC16F684) but the opcode bits are shuffled. compile with SDCC for `16f684`, run [tools/pic2fmd.py](tools/pic2fmd.py) on the HEX, flash.

## quick start

you need: an **ESP32-S3 DevKit** or a classic **ESP32 DevKit** (ESP32-WROOM-32), a USB cable, 4 dupont wires. for your own HEX also Python 3 with `pip install pyserial`.

1. **flash the ESP.** easiest: download `fmd-programmer-esp32s3.bin` or `fmd-programmer-esp32.bin` from [releases](https://github.com/TeaFaris/fmd-ft61f02x-programmer/releases/latest), open [esptool-js](https://espressif.github.io/esptool-js/) in Chrome or Edge, Connect, address `0x0`, Program. or build it yourself: `cd esp32 && pio run -e esp32s3 -t upload` (PlatformIO). an S3 board with only the native USB port: `fmd-programmer-esp32s3-usbcdc.bin` (not tested yet)
2. **wire it.** the ESP powers the chip, **nothing else may power it** (batteries out, board supply off):

   | FT61F023 pin | signal | ESP32-S3 | classic ESP32 | YonAnn lock hole |
   |---|---|---|---|---|
   | 1 | VDD | GPIO4 **and** GPIO7 | D33 **and** D32 | L5 |
   | 16 | GND | GND | GND | L4 |
   | 15 | PA0 / ISPCLK | GPIO5 | D25 | L1 |
   | 14 | PA1 / ISPDAT | GPIO6 | D26 | L2 |

   two ESP pins in parallel on VDD give more current, the second one also measures the voltage. on the S3 you can add GPIO15/16/17 to VDD too, they're driven the same way.
3. **check the chip** (read only, changes nothing):
   ```
   python3 tools/fmdflash.py --info
   ```
4. **flash:**
   ```
   python3 tools/fmdflash.py --hex your.hex
   ```
   if the chip is protected or has another config, it says so and wants `YES` before erasing. there's a test HEX in [firmware/](firmware/): `blink-pa4.hex` blinks pin 7 (PA4), 3 s on, 3 s off
5. **no PC, YonAnn lock:** wire it, press **BOOT** on the ESP. it finds out which board it is, flashes the right firmware and shows the result on its LED. details: [docs/yonann-lock.md](docs/yonann-lock.md)

any serial monitor at 115200 works too: `D` reads the chip, `h` lists the commands.

## writing your own firmware

```
cd mcu
./build.sh blink                      # build/blink.fmd.hex
python3 ../tools/fmdflash.py --hex build/blink.fmd.hex
```

- you need **SDCC** with the non-free PIC headers (`--use-non-free`) and **gputils**. I use SDCC 4.6.0 and gputils 1.5.2 from the Arch packages. the official SDCC builds from sourceforge have the non-free part, some Linux distro packages leave it out. if they're not on PATH, point `SDCC_ENV` to a script that sets it up
- [mcu/ft61f02x.h](mcu/ft61f02x.h) includes `pic16f684.h` and adds the FMD-only registers
- the config words in your HEX are ignored. `fmdflash.py` writes `00C4 01FB 0CF3 08FF`: internal RC, all pins I/O, protection off, checksum off, LVR off. other config: change `UCFG_TARGET` in [esp32/src/main.cpp](esp32/src/main.cpp) and [tools/fmdflash.py](tools/fmdflash.py)
- registers at `0x100` and up (bank 2): SDCC doesn't set the bank bit, use inline asm like [mcu/em4100.c](mcu/em4100.c)
- data EEPROM writes sometimes don't stick, write and check ([mcu/ee.c](mcu/ee.c))
- if the ESP stays connected while your code runs: ISPCLK high = single step debug mode, the chip almost stops. the ESP keeps CLK low, without the ESP it runs at full speed

## is it safe?

honest answer: it erases and writes a chip, so it can go wrong. this is what keeps it small:

- reading (`--info`, `D`, `i`) never writes
- the factory calibration (FCFG) is never written. the ESP firmware refuses any write or erase area except program memory and user config
- unprotecting erases the old program. a protected chip can't be read, so **the original firmware is gone for good**, there's no way to make a backup. `fmdflash.py` asks first, the BOOT button doesn't (it's meant for the locks)
- the config area is erased and rewritten in the same power session, the chip is never left with an empty config. the chip's own words 4-11 (look like trim values) are kept, then everything is read back and compared
- every write is verified, all 2048 words
- tested on FT61F023 in YonAnn lock boards (one YA-ID002, two V2.0), with an ESP32-S3 DevKit (CH343) and a classic ESP32 DevKit (CP2102). the PC scripts were rewritten for Windows support after my tests, if something is off there open an issue
- **the BOOT button flashes the lock firmware into whatever is connected.** don't press it with your own board on the wires

## my story

- **2026-11-22.** YonAnn locker locks, personal mode only. went through every master card function of the stock firmware: no public mode. wristbands are Mifare Classic 1K and the lock only looks at the UID.
- **2026-11-23.** chip marking sanded off, can't read it even wet with side light. multimeter: VDD pin 1, GND pin 16, a row of holes L1-L5 goes to pins 15, 14, nothing, 16, 1. ST-Link on L1/L2: `init mode failed`, so not ARM. guessed CMS SC8F072 first. a custom board from JLCPCB was too expensive.
- **2026-11-24.** UART sniff on L1: 0 bytes at every baud rate. found the reader (Ci522, an MFRC522 clone) and the motor driver (TC118AH). the VDD / GND / ISP pinout matched FMD FT61F02x one to one.
- same day, evening. wrote an ESP32 programmer from the bits of protocol people posted on EEVblog. **got into programming mode on the first try**, read the config. erase: nothing worked, 4 variants.
- same night. found the FMD-Link V2.7 programmer firmware in that EEVblog thread and FMD's Windows programmer on their site, disassembled both. three things were wrong: one key, not two. bank select mode `0x24`, not `0x25`. and my "only 4 bits get written" was the read protection masking the read the whole time. erased the config, wrote all 2048 words, read them back: OK, 8 seconds.
- then compiled C for it and nothing ran. FMD's compiler listing shows PIC opcodes and the HEX has different ones. lined up 18 of FMD's examples, `.lst` against `.hex`, got the table, wrote `pic2fmd.py`. our own code ran. the stock config had the checksum on, so foreign code never started, and with LVR on the chip reset every time the antenna switched on.
- public mode for YA-ID002 worked on a spare lock.
- **2026-12-07.** opened another lock: different board, V2.0, and **no reader chip at all**. same FT61F023, same holes.
- **2026-12-08.** it reads 125 kHz cards, not Mifare, and the MCU does it by itself.
- **2026-12-09/10.** found the 125 kHz parts with test programs that save their results to EEPROM: PWM carrier on PC3, the card's signal on PC1. sampled it, saw clean Manchester, EM4100 RF/64. wrote an EM4100 decoder that fits next to everything else in 2K words, public mode for V2.0. 29 reads, 0 wrong IDs. tested on two locks.
- **2026-12-10.** the ESP finds out the board type by itself (flashes a probe program, runs it, reads its answer from EEPROM) and flashes the right firmware on one BOOT press. no laptop at the locker.

technical details (protocol, config bits, opcode table): [docs/how-it-works.md](docs/how-it-works.md)

## which chips does it work on

**tested on real hardware:** FMD **FT61F023** SOP-16 (YonAnn lock boards YA-ID002 and V2.0).

**should work, not tested:** FT61F020, FT61F021A, FT61F021B, FT61F022A, FT61F022B, FT61F02F. FMD's own programmer uses the same algorithm for these (chip type 3). check VDD, GND, PA0 and PA1 in the datasheet for your package. the ESP writes and verifies 2048 words, a chip with less memory will fail the verify (the `m` command measures the size).

**not supported yet:** other FMD families: FT60F02x, FT60F01x, FT60F12x, FT61F04x, FT61F13x, FT61F14x, FT62Fxx, FT64F0Ax. they need a double key and another bank register. the switches are in the firmware (`k`, `b`) but untested. FT32F0xx is ARM, use SWD. got one of these? open an issue.

**programmer boards:** ESP32-S3 DevKitC style (USB through CH343 / CP2102, RGB LED on GPIO48) and classic ESP32 DevKit (ESP32-WROOM-32). both tested.

## what's where

| folder | what |
|---|---|
| [esp32/](esp32/) | programmer firmware, PlatformIO, Arduino |
| [tools/](tools/) | `fmdflash.py` (flash a HEX), `esp_cmd.py` (talk to the ESP), `pic2fmd.py` (PIC16 HEX to FMD), `make_lock_image.py` (put new lock firmware into the ESP) |
| [mcu/](mcu/) | C for the FT61F02x: header, blink, YonAnn public mode, readers, board probe, `build.sh` |
| [firmware/](firmware/) | ready HEX files with `SHA256SUMS`, built from `mcu/` byte for byte |
| [docs/](docs/) | [how it works](docs/how-it-works.md), [YonAnn lock](docs/yonann-lock.md) |

## links that helped me

- [EEVblog: Fremont Micro Devices microcontroller programming](https://www.eevblog.com/forum/projects/fremont-micro-devices-microcontroller-programming/): the start of the protocol and the FMD-Link firmware
- [Fremont Micro Devices](https://www.fremontmicro.com/): datasheets, their IDE and programmer software
- [SDCC](https://sdcc.sourceforge.net/) and [gputils](https://gputils.sourceforge.io/)
- [esptool-js](https://espressif.github.io/esptool-js/): flash the ESP from the browser
- [PlatformIO](https://platformio.org/)

## 中文简介

用 ESP32 给辉芒微（FMD）FT61F023 / FT61F02x 单片机烧录程序，不需要 FMD-Link 烧录器。只要四根线：VDD、GND、ISPCLK（PA0）、ISPDAT（PA1），不需要 VPP。可以读取芯片、解除读保护（会擦除原程序）、写入 HEX 并逐字校验。也包括用免费的 SDCC 编译 C 程序的方法（FMD 的指令编码和 PIC16 不同，用 tools/pic2fmd.py 转换），以及耀安（YonAnn）储物柜感应锁 YA-ID002 / V2.0 主板的公用模式固件：任何手环都能锁上空柜，同一个手环开锁。

## license

MIT, see [LICENSE](LICENSE). FMD, YonAnn and the chip names are only used to say what this works with. no FMD software or files are in this repo.
