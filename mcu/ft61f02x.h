/* FT61F02x (FMD) on SDCC: the core and SFR map match PIC16F684, plus a few FMD-only registers.
   Build with: sdcc -mpic14 -p16f684 --use-non-free  (see build.sh) */
#ifndef FT61F02X_H
#define FT61F02X_H
#include <pic16f684.h>

/* FMD-only SFRs (FT61F02x datasheet table 2-3 / 17-4) */
static __at(0x0088) volatile unsigned char WPUC;    /* PORTC weak pull-ups, 1 = on (default off) */
static __at(0x0089) volatile unsigned char WPD;     /* weak pull-downs: bit4 PA4, bit3 PC1, bit2 PC2, bit1 PC3 */
static __at(0x001B) volatile unsigned char MSCKCON;

#define CLRWDT() __asm clrwdt __endasm
#define NOP() __asm nop __endasm

/* 16 MHz HIRC, system clock = internal (OSCCON: IRCF=111, SCS=1) */
#define CLOCK_16MHZ() (OSCCON = 0x71)
#endif
