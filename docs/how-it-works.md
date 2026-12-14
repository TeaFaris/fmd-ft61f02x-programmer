---
title: FMD FT61F02x ISP programming protocol, config words and opcode encoding
description: How the FMD (Fremont Micro Devices) FT61F023 / FT61F02x is programmed over ISPCLK / ISPDAT. Entry key 0x1CA3, commands, erase and write sequences, read protection (CPB), UCFG layout and the FMD vs PIC16 opcode table.
---

# how it works

everything here was checked on FT61F023 (SOP-16) chips from YonAnn locker lock boards. the sequences come from the official FMD-Link V2.7 programmer firmware and from FMD's Windows programmer (its algorithm file for the FT61F02X family), I disassembled both and then tried every step on real chips with the ESP32. other FMD families use other sequences, see the end.

## wires

| chip pin (SOP-16) | signal | what |
|---|---|---|
| 1 | VDD | 3.3 V from the programmer. the programmer switches it, entry only works right after power on |
| 16 | GND | |
| 15 | PA0 / ISPCLK | clock, always driven by the programmer |
| 14 | PA1 / ISPDAT | data, both ways. the chip only pulls it low when it answers, so the programmer needs a pull-up |

no VPP, no high voltage, no MCLR. 3.3 V is enough for erase and write.

- the board must be really off before the next entry. on the lock boards that takes about 2 seconds (capacitors), the ESP waits 2 s with VDD low before every entry
- after programming, if the programmer stays connected: **ISPCLK high = the chip runs in single step debug mode**, one instruction per clock edge. keep ISPCLK low (the ESP does) or disconnect it
- the ESP pins leak a bit even as inputs, so a board powered from batteries "sees" the ESP. the firmware checks VDD on boot and does nothing while external power is there

## bits and frames

- bits go **LSB first**
- the programmer changes DAT while CLK is low, the chip samples on the **rising edge**
- when reading, the programmer releases DAT and samples it while CLK is high
- 100 kHz clock (5 us half period) works fine, it's not critical

three kinds of frames:

| frame | bits |
|---|---|
| exec | 5-bit opcode |
| write | 5-bit opcode, 8 bits of data, 1 dummy bit (0) |
| read | 5-bit opcode, 8 bits from the chip, 1 dummy bit |

## opcodes

| opcode | name | frame |
|---|---|---|
| `0x01` | latch | exec |
| `0x02` | erase | exec |
| `0x04` | address reset | exec |
| `0x05` | address +1 | exec |
| `0x06` | start | exec |
| `0x07` | end | exec |
| `0x08` | data, low 7 bits | write |
| `0x09` | data, high 7 bits | write |
| `0x0A` | mode | write |
| `0x0C` | read low 7 bits | read |
| `0x0D` | read high 7 bits | read |

in the sequences below `A<-x` means "write frame, opcode 0x0A, data x", same for `8<-` and `9<-`.

## modes (`A<-mode`)

| mode | area |
|---|---|
| `0x20` | read PROM (program memory, 2048 words of 14 bits on FT61F023) |
| `0x21` | read UCFG (user config, 12 words used) |
| `0x22` `0x25` `0x26` `0x29` `0x2A` | read FCFG (factory config / calibration). `0x29` is also used as "is the chip there" check |
| `0x23` | read data EEPROM |
| `0x24` | bank select |
| `0x30` | write / erase PROM |
| `0x31` | write / erase UCFG |
| `0x32` `0x35`... | write FCFG. **never use these**, that's the factory calibration. the ESP firmware refuses any write area except `0x30` and `0x31` |

## entry

```
VDD off (>= 2 s on a real board), VDD on
wait 3.2 ms
send 0x1CA3 (16 bits, LSB first)
wait 80 ms
```

one key. newer FMD chips want the key twice plus `A<-0x20`. on FT61F02x the second key is parsed as a command and breaks things. this was one of my bugs.

check: read one word of mode `0x29`. `0x3FFF` means nobody answered (no chip, bad wire, no entry).

## read

```
A<-mode, exec 4
per word: read 0x0D (high 7 bits), read 0x0C (low 7 bits), exec 5
```

word = `high << 7 | low`.

data EEPROM: `A<-0x23`, then per byte `9<-address, exec 1, read 0x0C`. addresses `0x00-0x0F` read unreliably over ISP on my chips, so my firmware keeps its data at `0x20` and up.

## bank select

```
A<-0x24, 9<-0x1A, 8<-data, exec 6
```

data `0x08` = whole array (for erase), `0x00` = for writing. I had `0x25` here at first, the bank was never selected and erase cleared one row only.

## erase

```
A<-0x20, bank select(0x08), exec 4, A<-area, exec 2, wait 50 ms, exec 7
```

- area `0x30`: PROM only, UCFG stays
- area `0x31`: UCFG **and** PROM. this is how the read protection goes away

the 50 ms and 1.5 ms below are written in the chip itself, FCFG `0x29` word 5 = `0x0515` (0x05 x 10 ms erase, 1 ms + 5 x 100 us write).

## write

```
exec 4, A<-0x56, A<-0x20, bank select(0x00), exec 4
per word:
  if word == 0x3FFF:  exec 5            (blank, skip it like the official tool)
  else:               A<-area, 9<-word >> 7, 8<-word & 0x7F, exec 1, exec 6,
                      wait 1.5 ms, wait 1.5 ms, exec 7, exec 5
```

then power off, enter again, read everything back and compare. the ESP does this for all 2048 words.

## read protection

- **CPB = bit 6 of UCFG word 0, 0 = protected**
- a protected chip still answers, but PROM reads back as `data | 0x0F9F`. only bits 5, 6, 12, 13 are real. so it looks like "the chip only writes 4 bits". for a whole night I thought my write was broken, it was the protection hiding the read
- there's no way to read a protected program. the only way out is erasing UCFG (area `0x31`), which takes PROM with it
- the ESP does the UCFG erase and rewrite in the **same power session**: read UCFG, erase, write words 0-3 with the new config and words 4-11 back as they were (they look like per chip trim values), power off, read back, compare. a chip is never power cycled with a blank UCFG

## UCFG layout

from FMD's Windows programmer:

| word | bits | what |
|---|---|---|
| 0 | 7 `CPDB` | data EEPROM protection, 1 = off |
| 0 | 6 `CPB` | program protection, 1 = off |
| 0 | 5 `MCLRE` | 1 = PA5 is reset input, 0 = normal I/O |
| 0 | 4 `PWRTEB` | power up timer, 0 = on |
| 0 | 3 `WDTE` | watchdog always on |
| 0 | 2-0 `FOSC` | oscillator, 4 = internal RC with I/O on both pins |
| 1 | 6 `CSUMENB` | checksum check at boot, 1 = off |
| 1 | 5 `TSEL` | 1 = 2T instruction cycle |
| 1 | 4 `FCMEN` | fail safe clock monitor |
| 1 | 3 `IESO` | two speed start up |
| 1 | 2 `RDCTRL` | what reading PORTx returns for output pins: the latch or the pin |
| 1 | 1-0 `LVREN` | low voltage reset: 0 on, 1 software, 2 off in sleep, 3 off |
| 2 | 3-0 `LVRS` | LVR level, 2 = 1.8 V ... 9 = 4.1 V |

bits 8-11 of the words are checksum nibbles, ignored while the checksum is off.

what the YonAnn locks had from the factory: `0084 01BA 0CF3 08FF`, protected, **checksum on**. with the checksum on, a chip with someone else's code doesn't start, so it has to go off.

what this tool writes: `00C4 01FB 0CF3 08FF` = internal RC, I/O on all pins, WDT controlled by software, protection off, checksum off, LVR off (with LVR on, the lock rebooted every time the RFID antenna switched on and pulled the battery down). the config records in your HEX file are ignored. if you need another config change `UCFG_TARGET` in [esp32/src/main.cpp](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/esp32/src/main.cpp) and in [tools/fmdflash.py](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/tools/fmdflash.py).

## instruction set: PIC16, but shuffled

FT61F02x has the PIC16 midrange core: 14-bit instructions, same mnemonics, the special function registers are at the same addresses as on PIC16F684 (plus a few FMD extras like `WPUC`, `WPD`). FMD's IDE is built on the HI-TECH / XC8 compiler. but the binary opcodes are **permuted**: the `.lst` file of FMD's own compiler shows PIC codes and the `.hex` has different ones. I lined up 18 of FMD's example projects (`.lst` against `.hex`), counted opcode frequencies in their assembly examples and tested the rest on the chip.

MOVWF and CLRF:

| instr | PIC | FMD |
|---|---|---|
| MOVWF f | `0080 \| f` | `0180 \| f` |
| CLRF f | `0180 \| f` | `0100 \| f` |

other byte oriented instructions (`00 nnnn dfff ffff`), only the 4-bit `nnnn` changes:

| PIC nnnn | instr | FMD nnnn |
|---|---|---|
| 2 | SUBWF | C |
| 3 | DECF | D |
| 4 | IORWF | 3 |
| 5 | ANDWF | 2 |
| 6 | XORWF | 4 |
| 7 | ADDWF | B |
| 8 | MOVF | 8 |
| 9 | COMF | F |
| A | INCF | 9 |
| B | DECFSZ | E |
| C | RRF | 6 |
| D | RLF | 5 |
| E | SWAPF | 7 |
| F | INCFSZ | A |

bit oriented: BCF `10xx` stays, **BSF and BTFSC are swapped** (BSF -> `18xx`, BTFSC -> `14xx`), BTFSS `1Cxx` stays.

literal and control:

| PIC | FMD |
|---|---|
| CALL `20xx` | `30xx` |
| GOTO `28xx` | `38xx` |
| MOVLW `30xx` | `2Axx` |
| RETLW `34xx` | `21xx` |
| IORLW `38xx` | `25xx` |
| ANDLW `39xx` | `24xx` |
| XORLW `3Axx` | `26xx` |
| SUBLW `3Cxx` | `28xx` |
| ADDLW `3Exx` | `27xx` |
| NOP `0000` | `0000` |
| CLRWDT `0064` | `0001` |
| SLEEP `0063` | `0002` |
| RETURN `0008` | `0004` |
| RETFIE `0009` | `0009` |

unknown: CLRW, OPTION, TRIS. [tools/pic2fmd.py](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/tools/pic2fmd.py) stops with an error if it meets one. SDCC doesn't use them for normal C.

so the free toolchain is: SDCC `-mpic14 -p16f684 --use-non-free`, then `pic2fmd.py in.hex out.hex`. [mcu/build.sh](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/mcu/build.sh) does both.

## SDCC traps

- **bank 2 registers** (`0x100` and up, PWM4 on FT61F023 for example): SDCC never sets `STATUS.6` (RP1). write them in inline asm and select the bank by hand, see `em4100.c`
- **data EEPROM writes sometimes don't stick** on these chips. write, read back, retry (`ee.c`)
- **RDCTRL**: with the default config, reading a port gives you the output latch for output pins, not the pin level
- unused pins: make them outputs at 0. a floating input next to a motor driver input is a bad day (on the lock, PA3 as input with pull-up = motor runs forever)

## other FMD chips

FMD's own programmer sorts chips into types. FT61F02x is type 3: FT61F020, FT61F021A/B, FT61F022A/B, FT61F023, FT61F02F all use this algorithm. I tested FT61F023 only.

other types (FT60F02x, FT60F01x / FT60F12x, FT61F04x, FT61F13x / FT61F14x, FT64F0Ax, FT62Fxx, ...) use the double key, a different bank register (`9<-0xFA`), a preamble before bank select and a 100 us pause after every mode write. the ESP firmware still has switches for these (`k` double key, `b` bank register) from when I was guessing, but none of it is tested. if you have one of those chips, open an issue.

FT32F0xx is ARM, different story, use SWD.
