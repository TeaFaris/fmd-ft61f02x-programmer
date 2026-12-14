---
title: FMD FT61F023 / FT61F02x programmer with an ESP32, no FMD-Link
description: Read, unprotect and program FMD (Fremont Micro Devices, 辉芒微) FT61F023 / FT61F02x chips with an ESP32 over ISPCLK / ISPDAT. Free C toolchain with SDCC, public mode firmware for YonAnn RFID locker locks. Прошивка FMD FT61F023 через ESP32, общий режим для замков шкафчиков YonAnn.
---

# FMD FT61F023 / FT61F02x programmer with an ESP32

program an FMD (Fremont Micro Devices, 辉芒微) **FT61F023** or another **FT61F02x** without the FMD-Link programmer. an ESP32-S3 or classic ESP32 DevKit and 4 wires: VDD, GND, ISPCLK (PA0), ISPDAT (PA1). it reads the chip, removes the read protection (that erases the old program), writes your HEX and verifies it. ready .bin for the ESP, flash it from the browser.

the chip is a PIC16 core with shuffled opcodes, so C works with the free SDCC compiler plus a small translator. and if you have **YonAnn / Yaoan RFID locker locks** (boards YA-ID002 and V2.0) stuck in personal mode: there's public mode firmware, one button press on the ESP flashes a lock.

- [the full story, quick start, which chips](https://github.com/TeaFaris/fmd-ft61f02x-programmer#readme)
- [simple step by step guide](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/GUIDE.md)
- [how it works: ISP protocol, config words, opcode table](how-it-works.md)
- [YonAnn locker lock: public mode, pinout, flashing, LED codes](yonann-lock.md)
- [download the ESP32 firmware](https://github.com/TeaFaris/fmd-ft61f02x-programmer/releases/latest)

---

# Программатор FMD FT61F023 / FT61F02x на ESP32

прошивка FMD (Fremont Micro Devices, 辉芒微) **FT61F023** и других **FT61F02x** без программатора FMD-Link. ESP32-S3 или обычная ESP32 DevKit и 4 провода: VDD, GND, ISPCLK (PA0), ISPDAT (PA1). читает чип, снимает защиту от чтения (старая программа при этом стирается), пишет твой HEX и сверяет. готовый .bin для ESP заливается прямо из браузера.

внутри ядро PIC16 с перемешанными кодами команд, поэтому C собирается бесплатным SDCC и маленьким переводчиком. а если у тебя **электронные замки для шкафчиков YonAnn / Yaoan** (платы YA-ID002 и V2.0) только с личным режимом: есть прошивка общего режима, замок шьётся одной кнопкой на ESP.

- [история, быстрый старт, какие чипы](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/README.ru.md)
- [простой гайд по шагам](https://github.com/TeaFaris/fmd-ft61f02x-programmer/blob/main/GUIDE.ru.md)

---

# 辉芒微 FT61F023 / FT61F02x ESP32 烧录器

用 ESP32 给辉芒微（FMD）FT61F023 / FT61F02x 烧录程序，不需要 FMD-Link。四根线：VDD、GND、ISPCLK（PA0）、ISPDAT（PA1）。可以读芯片、解除读保护（会擦除原程序）、写入 HEX 并校验。包括耀安（YonAnn）储物柜感应锁 YA-ID002 / V2.0 的公用模式固件。
