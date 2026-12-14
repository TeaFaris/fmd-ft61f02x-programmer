/* Board identification probe. The ESP programmer flashes and runs this (ESP power 3.3 V, batteries out, front panel
   unplugged) before the real image, reads the answer from the data EEPROM and picks the firmware for that board.
     1) V2.0 test first (passive, nothing is driven): PA2 (leg 13), PA3 (leg 12) and PC0 (leg 11) sit on the V2.0
        reader bias network: 42-44 % VDD on batteries (2026-12-09), 48 % on ESP power with the panel unplugged
        (2026-12-10). On YA-ID002 PA2/PA3 are the TC118AH motor inputs and PC0 the buzzer drive (all near 0).
     2) otherwise YA-ID002 test: the Ci522 must answer on NSS PC3, SCK PC2, MOSI PA4, MISO PC4 with NRSTPD PA5 high
        (register write/read-back + VersionReg).
   EEPROM: E0 = result: A1 = YA-ID002 (Ci522, Mifare), B2 = V2.0 (125 kHz EM4100), EE = unknown
           E1 = PA3 level, E2 = PC0 level, E3 = PA2 level (0..255 of VDD), E4 = Ci522 VersionReg (00 if not tried)
           E5 = run counter (+1 per run: the ESP checks it changed, so a stale E0 from an old run is never trusted)
   Build: ./build.sh boardid */
#include "ft61f02x.h"
#include "ee.c"
#include "ci522.c"

static void ms(unsigned char n) {      /* n ms, Timer1 1 us ticks */
  while (n--) { TMR1H = 0xFC; TMR1L = 0x18; TMR1IF = 0; while (!TMR1IF) CLRWDT(); }
}

static unsigned char level(unsigned char chs) {  /* VDD-referenced ADC, top 8 bits, after the hold cap has settled */
  unsigned char i, v = 0;
  unsigned int s = 0;
  ADCON0 = (chs << 2) | 1;                       /* left-justified, VDD reference, ADC on */
  for (i = 0; i < 48; i++) {                     /* high-impedance nodes need many conversions to settle */
    ADCON0 |= 0x02;
    while (ADCON0 & 0x02) ;
    v = ADRESH;
    if (i >= 32) s += v;
  }
  return s >> 4;
}

static unsigned char mid(unsigned char v) { return v >= 64 && v <= 166; }   /* 25 % .. 65 % VDD */

void main(void) {
  unsigned char a3, c0, a2, ver = 0, res = 0xEE, i;
  CLOCK_16MHZ();
  PORTA = 0; PORTC = 0;
  TRISA = 0xFF; TRISC = 0x3F;      /* everything input: nothing driven during the passive test */
  OPTION_REG = 0x88;               /* no PORTA pull-ups */
  WPUA = 0; WPUC = 0; WPD = 0;
  ANSEL = 0x3C;                    /* AN2 PA2, AN3 PA3, AN4 PC0, AN5 PC1 analog */
  CMCON0 = 0x07;
  ADCON1 = 0x20;                   /* ADC clock = SysClk / 32 */
  T1CON = 0x31;
  ms(100);

  a3 = level(3); c0 = level(4); a2 = level(2);
  if (mid(a2) && mid(a3) && mid(c0)) {
    res = 0xB2;
  } else {
    ANSEL = 0x00;
    PORTA = 0x20; TRISA = 0xDF;    /* PA5 = 1: Ci522 NRSTPD (and motor-driver enable on YA-ID002) */
    spi_init();
    ms(50);
    for (i = 0; i < 50; i++) {     /* until a register write sticks (reader oscillator running) */
      rc_write(0x2D, 0x5A);
      if (rc_read(0x2D) == 0x5A) break;
      ms(2);
    }
    ver = rc_read(0x37);
    if (i < 50 && ver != 0x00 && ver != 0xFF) res = 0xA1;
    PORTA = 0; TRISA = 0xFF; TRISC = 0x3F;
  }
  ee_write(0xE1, a3); ee_write(0xE2, c0); ee_write(0xE3, a2); ee_write(0xE4, ver);
  ee_write(0xE0, res);
  ee_write(0xE5, ee_read(0xE5) + 1);   /* last: marks this run's result as complete */
  while (1) CLRWDT();
}
