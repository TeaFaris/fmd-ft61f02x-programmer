---
title: YonAnn RFID locker lock public mode firmware (YA-ID002, V2.0, FT61F023)
description: Turn a YonAnn / Yaoan RFID cabinet lock (gym, sauna, pool locker, wristband lock, boards YA-ID002 and V2.0) from personal mode into public mode. Pinout, wiring, flashing with an ESP32, LED codes, troubleshooting.
---

# YonAnn locker lock: public mode firmware

the YonAnn (Yaoan, 耀安, Guangzhou) RFID locker locks: the cheap cabinet locks you see in gyms, saunas and swimming pools. you touch a wristband to the front panel and the latch moves. inside there's a main board with an FMD FT61F023 whose marking is sanded off.

the factory firmware I had does **personal mode** only: a lock learns one wristband and from then on only that wristband opens it. for a changing room you want **public mode**: any wristband closes a free locker, the same wristband opens it again and the locker is free for the next person. the seller page says "contact customer service" for anything else, so I wrote my own.

## what public mode does

| what happens | what the lock does | signal (LED and beep together) |
|---|---|---|
| batteries in | opens the latch (if the locker was taken: closes it) | "ta-da-dam" tune |
| first start after flashing | clears its memory, no master card yet | 5 quick flashes, then the tune |
| locker free, **any** wristband | **closes**, remembers this wristband | 1 long |
| locker taken, **the same** wristband | **opens**, forgets it, locker is free again | 2 short |
| locker taken, another wristband | nothing | 5 fast |
| **master card**, any state | **opens**, locker is free | 3 short |
| hold the **setup button** ~1 s | LED on, waits 10 s for a master card | LED on |
| ...and touch a card | this card is the new master (the old one is forgotten) | 3 short |

- hold the wristband about 1 second. take it away for a second between actions
- the wristband ID and the master card are kept in the data EEPROM: **changing the batteries resets nothing**. a taken locker stays taken
- closing needs two identical reads in a row, so a misread can't lock the owner out

## which board do you have

![YonAnn locker lock opened from the back](images/lock-inside.jpg)

![YonAnn YA-ID002 board, chip markings](images/ya-id002-chips.jpg)

![YonAnn YA-ID002 lock board, ISP holes L1-L5](images/ya-id002-isp-holes.jpg)

![YonAnn V2.0 lock board, ISP holes L1-L5](images/v2-isp-holes.jpg)

| | **YA-ID002** | **V2.0** |
|---|---|---|
| marking | `YA-ID002` + date `2024...` | front `V2.0` and `2025/04/9`, back `YA ID002 20240715` |
| chips | FT61F023 + **Ci522** (small square QFN, 27.12 MHz crystal next to it) + TC118AH | FT61F023 + TC118AH, **no reader chip** |
| reads | 13.56 MHz Mifare (UID only) | 125 kHz EM4100 (done in software by the MCU) |
| firmware | `yonann-public-YA-ID002-v1.1.hex` | `yonann-public-V2.0-v1.0.hex` |
| programming holes | L1-L5, left edge | L1-L5, left of the MCU, **same order** |

the back side of both says `YA ID002 20240715`, look at the front. the front panel board (antenna, LED, micro-USB for emergency power only) says `MODEL:YA-SA005/015/H1`, `DATE:2023-03-15`:

![YonAnn front panel board YA-SA005/015/H1](images/front-panel-board.jpg)

you don't have to tell them apart yourself, the ESP does it (below). Mifare wristbands don't work on V2.0 and EM4100 ones don't work on YA-ID002.

## flashing

what you need: the ESP32 programmer from this repo, 4 male dupont wires (they go straight into the holes), a screwdriver, a master card and one wristband to test.

1. **batteries out. always, before the wires.** the ESP powers the board
2. wires:

| hole | chip pin | ESP32-S3 | classic ESP32 |
|---|---|---|---|
| L5 | 1 VDD | GPIO4 **and** GPIO7 | D33 **and** D32 |
| L4 | 16 GND | GND | GND |
| L1 | 15 ISPCLK | GPIO5 | D25 |
| L2 | 14 ISPDAT | GPIO6 | D26 |
| L3 | - | nothing | nothing |

3. press **BOOT** on the ESP (or send `*` from the PC). the ESP unprotects the chip if it still has the factory firmware, flashes a small probe program to find out the board type, flashes the right firmware, verifies it and runs it for 4.5 s (the lock beeps, the motor twitches)
4. watch the ESP LED:

| ESP32-S3 (RGB LED) | classic ESP32 (blue LED) | meaning |
|---|---|---|
| blue, about 40 s | fast blinking | working |
| **green** steady | steady | done, it was a **YA-ID002** |
| **cyan** steady | steady | done, it was a **V2.0** |
| red, 1 flash every 3 s | 1 flash | no contact with the chip: wires, GND, batteries out? |
| red, 2 flashes | 2 flashes | unprotect failed, press BOOT again |
| red, 3 flashes | 3 flashes | program / verify failed twice: press the wires in (L5 and L4 especially), BOOT again |
| red, 4 flashes | 4 flashes | **batteries are in the lock**, the ESP did nothing. take them out, press BOOT |
| red, 5 flashes | 5 flashes | board type not recognised. the chip has only the probe program now. check the wires, BOOT again. still 5: flash from the PC and read the log |
| purple steady | slow blinking | the ESP was powered up with batteries in the lock and waits until they're out |

5. disconnect the wires, put the batteries in: 5 quick flashes (first start), the tune, the latch opens
6. **learn the master card:** hold the setup button (small square button on the board) about 1 s until the LED is on, release, touch the master card: 3 short
7. test: wristband (closes, 1 long), same wristband (opens, 2 short), wristband again (closes), master card (opens, 3 short)

notes:
- **pressing BOOT = OK to erase the factory firmware.** there's no question. don't press it with a lock you didn't mean to flash, and never with some other board connected. auto flash on ESP power up is off (`!` toggles it)
- classic ESP32 can't show the board type, steady = flashed. some boards have no user LED at all, then watch the lock, or put any LED with a 220-470 ohm resistor between D2 and GND
- the always-on green LED on the S3 board is its power LED, not a status
- the front panel cable can stay plugged in (tested on V2.0)
- flashing a lock that already has this firmware doesn't erase anything first. a **new version** starts with a clean memory (5 flashes), learn the master card again. the same version keeps the memory

### from the PC instead

```
python3 tools/fmdflash.py
```

same steps, but you see everything: it saves the chip config to `backups/`, asks `Type YES` before erasing the factory firmware, prints the detected board (`BOARD: V2.0 (125 kHz EM4100) -> yonann-public-V2.0-v1.0.hex`) and ends with `PROGRAM OK`. `--hex firmware/yonann-public-YA-ID002-v1.1.hex` skips the board detection.

**honest note:** the board detection was tested on V2.0 boards with both ESPs. the YA-ID002 detection (it looks for the Ci522 chip) has not met a real YA-ID002 yet. the YA-ID002 firmware itself was tested on a real lock. so for your first YA-ID002, flash from the PC and look at the `BOARD:` line, or use `--hex`. if it worked, tell me in an issue.

## if something goes wrong

| what you see | what to do |
|---|---|
| `ESP does not answer` | USB cable. press RST on the ESP, run again. still nothing: reflash the ESP |
| `ESP is in BATTERY MODE` | it saw batteries. take them out, `python3 tools/esp_cmd.py q 30`, run again |
| `cannot enter programming mode` | batteries out? wires L1 L2 L4 L5 firm? GND? try 2-3 times |
| `UCFG read-back mismatch` | **don't put the batteries in.** run it again. if it repeats, stop and open an issue with the log from `backups/` |
| `programming failed` | run again (the erase is done, no YES question this time) |
| `board type not recognised` | wires firm? run again. the `probe:` line has the levels on PA3/PC0/PA2 (V2.0: around 45 %) and the Ci522 VersionReg (YA-ID002: not 00/FF) |
| nothing blinks after the batteries go in | batteries firm? (bad contact is the usual reason). ESP wires disconnected? |
| **motor keeps running** | **batteries out right away.** wrong firmware for this board. don't repeat, open an issue |
| wristband not read | touch it to the antenna area of the front panel, 1-2 s. weak batteries = weak reader. V2.0 reads at about 2 cm |

## pinout

SOP-16 FT61F023, same on both boards: 1 VDD, 2 PA7, 3 PA6, 4 PA5, 5 PC3, 6 PC2, 7 PA4, 8 PC5, 9 PC4, 10 PC1, 11 PC0, 12 PA3, 13 PA2, 14 PA1, 15 PA0, 16 GND.

**YA-ID002:**

| pin | port | what |
|---|---|---|
| 2 | PA7 | LED (1 = on) |
| 3 | PA6 | setup button (0 = pressed, weak pull-up) |
| 4 | PA5 | Ci522 NRSTPD **and the motor driver enable**: keep it 1 the whole time |
| 5, 6, 7, 9 | PC3, PC2, PA4, PC4 | Ci522 SPI: NSS, SCK, MOSI, MISO |
| 13 | PA2 | motor OPEN (TC118AH INA) |
| 12 | PA3 | motor CLOSE (TC118AH INB) |
| 11 | PC0 | buzzer (passive, needs a ~2.5 kHz square wave) |
| 8, 10 | PC5, PC1 | unused, **keep them outputs at 0** |
| 14, 15 | PA1, PA0 | ISPDAT, ISPCLK |

**V2.0:**

| pin | port | what |
|---|---|---|
| 7 | PA4 | LED on the front panel (1 = on) |
| 4 | PA5 | setup button (1 = pressed) |
| 9 | PC4 | buzzer (passive) |
| 8 | PC5 | motor OPEN |
| 6 | PC2 | motor CLOSE |
| 5 | PC3 | 125 kHz antenna drive (PWM4) |
| 13 | PA2 | envelope detector |
| 10 | PC1 | card signal, AC coupled, about 0 V with ~140 mV Manchester bumps (ADC with the internal 2 V reference) |

the motor runs 600 ms per move. the Ci522 is an MFRC522 clone (VersionReg `0x92`), the usual MFRC522 register map works.

## inside the firmware

- [mcu/pubmode.c](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/mcu/pubmode.c) for YA-ID002 (reader: [mcu/ci522.c](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/mcu/ci522.c)), [mcu/pub2.c](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/mcu/pub2.c) for V2.0 (reader: [mcu/em4100.c](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/mcu/em4100.c))
- the MCU sleeps on the watchdog (~0.5 s) between polls. YA-ID002 powers the reader only for a poll. V2.0 switches the carrier on for ~8 ms and reads (~90 ms) only if a card signal shows up
- EM4100 in software: 125 kHz carrier from PWM4, the card's Manchester (RF/64, 256/512 us) sampled every 48 us on PC1, threshold from a 4 ms min/max window, then the normal EM4100 frame check (9 ones header, 10 row parities, column parities, stop bit)
- EEPROM: master card at `0x20`, master flag `0x24` (YA-ID002) / `0x25` (V2.0) = `5A`, state `0x28`, wristband ID from `0x29`, firmware magic `0x2F`. a new release changes the magic so it starts clean
- board detection ([mcu/boardid.c](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/mcu/boardid.c)): on V2.0, PA2 / PA3 / PC0 sit on the 125 kHz bias network at about 45 % of VDD. on YA-ID002 they're the motor inputs and the buzzer, near 0. if it's not V2.0 it checks that a Ci522 answers. the answer goes to EEPROM `E0` (`A1` = YA-ID002, `B2` = V2.0, `EE` = no idea) with a run counter in `E5`, the ESP reads it back

## traps I stepped in

- **PA3 must not be an input with pull-up** on YA-ID002: that's "close", the motor runs without stopping
- **PA5 must stay on** while the motor moves, it also enables the motor driver
- the reader with both antenna halves on (`TxControl = 0x83`) is too much for the ESP's 3.3 V, the Ci522 resets. from batteries it's fine. the firmware checks and drops to one half (`0x81`) if needed
- right after the reader powers up, the first register writes get lost. the firmware writes until it sticks
- with **LVR on** the chip reset every time the antenna switched on (battery dip). that's why the config has LVR off
- the lock only checks the wristband's ID, it doesn't use the card's memory or keys. same as the factory firmware. an ID can be cloned to a blank card, keep that in mind
