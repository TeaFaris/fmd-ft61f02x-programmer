/* PUBLIC MODE firmware for the YonAnn locker lock, main board YA-ID002 (MCU FMD FT61F023, Ci522 Mifare reader).
 *
 *   free   + any bracelet      -> remember its UID, close  (LED: 1 long)
 *   locked + same bracelet     -> open, forget             (LED: 2 short)
 *   locked + other bracelet    -> nothing                  (LED: 5 fast)
 *   any    + master card       -> open, forget             (LED: 3 short)
 *   setup button held          -> learn master card: LED on, present the card within 10 s (LED: 3 short = saved)
 *   power-up                   -> "ta-da" tune; the very first boot after flashing adds 5 quick flashes before it
 *
 * State (free/locked + UID) and the master UID live in data EEPROM, so they survive a battery change.
 * The reader is powered only during a poll (NRSTPD), the MCU sleeps on the WDT (~0.5 s) between polls.
 *
 * Pins (found 2026-11-24): LED PA7, button PA6 (active low), Ci522 NRSTPD PA5, NSS PC3, SCK PC2,
 * MOSI PA4, MISO PC4; motor OPEN PA2, CLOSE PA3 (TC118AH INA/INB); buzzer PC0 (active high).
 * Build: ./build.sh pubmode  (SDCC -> tools/pic2fmd.py, FMD opcode encoding)
 */
#include "ft61f02x.h"
#include "ee.c"
#include "ci522.c"

/* ---------- EEPROM layout (keep away from 0x00-0x0F) ---------- */
#define EE_MASTER     0x20    /* 4 bytes */
#define EE_MASTER_OK  0x24    /* 0x5A = master stored */
#define EE_STATE      0x28    /* 0x00 free, 0x01 locked */
#define EE_UID        0x29    /* 4 bytes, valid when locked */
#define EE_INIT       0xFE    /* FMD EEPROM wake-up quirk cell */
#define EE_MAGIC      0x2F    /* = FW_MAGIC once this firmware version initialised its EEPROM layout */
#define FW_MAGIC      0xB1    /* change for every release: a new version starts clean (5 flashes, master re-learn) */

#define MOTOR_MS      600
#define LED_ON()      (PORTA |= 0x80)
#define LED_OFF()     (PORTA &= 0x7F)
#define BUTTON_DOWN() (!(PORTA & 0x40))

/* Ci522 / MFRC522 registers */
#define CommandReg    0x01
#define ComIrqReg     0x04
#define ErrorReg      0x06
#define FIFODataReg   0x09
#define FIFOLevelReg  0x0A
#define BitFramingReg 0x0D
#define ModeReg       0x11
#define TxControlReg  0x14
#define TxASKReg      0x15
#define RFCfgReg      0x26
#define TModeReg      0x2A
#define TPrescalerReg 0x2B
#define TReloadRegH   0x2C
#define TReloadRegL   0x2D

static unsigned char buf[5];
static unsigned char uid[4];
static unsigned char locked;
static unsigned char armed;        /* 1 = the card from the last action has been taken away */
static unsigned char absent;

/* ---------- timing: Timer1, 1:8 prescaler, 8 MHz instruction clock -> 1 us per tick ---------- */
static void delay_ms(unsigned int ms) {
  while (ms--) {
    TMR1H = 0xFC; TMR1L = 0x18;        /* 65536 - 1000 */
    TMR1IF = 0;
    while (!TMR1IF) CLRWDT();
  }
}

/* passive buzzer on PC0: needs a square wave. 200 us half period = 2.5 kHz. */
static void tone_ms(unsigned int ms) {
  unsigned char h;
  while (ms--) {
    for (h = 0; h < 5; h++) {
      TMR1H = 0xFF; TMR1L = 0x38;      /* 65536 - 200 */
      TMR1IF = 0;
      PORTC ^= 0x01;
      while (!TMR1IF) ;
    }
    CLRWDT();
  }
  PORTC &= 0xFE;
}

/* one note: half period in us (Timer1 1 us ticks), number of full periods */
static void note(unsigned int half, unsigned int cycles) {
  unsigned int reload = (unsigned int)(0 - half);
  while (cycles--) {
    TMR1H = reload >> 8; TMR1L = reload & 0xFF; TMR1IF = 0; PORTC ^= 0x01; while (!TMR1IF) ;
    TMR1H = reload >> 8; TMR1L = reload & 0xFF; TMR1IF = 0; PORTC ^= 0x01; while (!TMR1IF) ;
    CLRWDT();
  }
  PORTC &= 0xFE;
}

/* "flashed OK" tune, played once on the first boot after flashing: C6 E6 G6 C7 .. G6 C7 */
static void melody(void) {
  LED_ON();
  note(478, 157); note(379, 198); note(319, 235); note(239, 628);
  LED_OFF(); delay_ms(80); LED_ON();
  note(319, 188); note(239, 1046);
  LED_OFF();
}

static void blink(unsigned char n, unsigned int on, unsigned int off) {   /* LED + beep */
  while (n--) { LED_ON(); tone_ms(on); LED_OFF(); delay_ms(off); }
}

/* ---------- motor ---------- */
#ifdef NOMOTOR
static void motor_open(void)  { delay_ms(MOTOR_MS); }
static void motor_close(void) { delay_ms(MOTOR_MS); }
#else
/* PA5 is not only the reader's NRSTPD: it also powers/enables the motor driver (motor did not move with
   PA5 low, 2026-11-24). PA5 is switched on once at boot and stays on; the reader idles in soft power-down. */
/* Verified 2026-11-24 (motorid test): PA2 = OPEN, PA3 = CLOSE, PC0 = buzzer (active, DC high = beep). */
static void motor_open(void)  { PORTA |= 0x04; delay_ms(MOTOR_MS); PORTA &= 0xFB; }
static void motor_close(void) { PORTA |= 0x08; delay_ms(MOTOR_MS); PORTA &= 0xF7; }
#endif


/* ---------- reader ---------- */
static unsigned char rdy;
static unsigned char txmode = 0x83;    /* both antenna drivers; falls back to TX1 only if the reader browns out */

static void reader_cfg(void) {
  rc_write(TModeReg, 0x80);            /* timer auto start, f = 13.56 MHz / (2*169+1) = 40 kHz */
  rc_write(TPrescalerReg, 0xA9);
  rc_write(TReloadRegH, 0x00);
  rc_write(TReloadRegL, 0x64);         /* 100 x 25 us = 2.5 ms receive timeout (also our "alive" marker) */
  rc_write(TxASKReg, 0x40);            /* 100 % ASK */
  rc_write(ModeReg, 0x3D);             /* CRC preset 6363 */
  rc_write(RFCfgReg, 0x70);            /* max receiver gain */
}

static void reader_wait_writable(void) {
  for (rdy = 0; rdy < 50; rdy++) {     /* until register writes stick (oscillator running) */
    rc_write(TReloadRegL, 0x5A);
    if (rc_read(TReloadRegL) == 0x5A) break;
    delay_ms(1);
  }
}

static void reader_power_up(void) {    /* once at boot: PA5 on, configure, then soft power-down */
  spi_init();
  PORTA |= 0x20;
  delay_ms(50);
  reader_wait_writable();
  reader_cfg();
  rc_write(CommandReg, 0x10);          /* soft power-down */
}

static void reader_on(void) {
  rc_write(CommandReg, 0x00);          /* leave soft power-down */
  delay_ms(2);
  if (rc_read(TReloadRegL) != 0x64) {  /* registers lost (reader reset): reconfigure */
    reader_wait_writable();
    reader_cfg();
  }
  rc_write(TxControlReg, txmode);      /* antenna on */
  delay_ms(3);
  if (txmode == 0x83 && rc_read(TReloadRegL) != 0x64) {   /* reader browned out by the antenna current */
    txmode = 0x81;
    reader_wait_writable();
    reader_cfg();
    rc_write(TxControlReg, txmode);
    delay_ms(3);
  }
}

static void reader_off(void) {
  rc_write(TxControlReg, 0x80);        /* antenna off */
  rc_write(CommandReg, 0x10);          /* soft power-down (PA5 stays on) */
}

/* returns number of bytes received into buf (0 = timeout / error) */
static unsigned char last_irq, last_err;
static unsigned char transceive(unsigned char ntx, unsigned char framing) {
  unsigned char i, irq, n;
  rc_write(CommandReg, 0x00);
  rc_write(ComIrqReg, 0x7F);
  rc_write(FIFOLevelReg, 0x80);
  for (i = 0; i < ntx; i++) rc_write(FIFODataReg, buf[i]);
  rc_write(BitFramingReg, framing);
  rc_write(CommandReg, 0x0C);          /* Transceive */
  rc_write(BitFramingReg, framing | 0x80);
  for (i = 0; i < 250; i++) {
    irq = rc_read(ComIrqReg);
    last_irq = irq;
    if (irq & 0x30) break;             /* RxIRq | IdleIRq */
    if (irq & 0x01) return 0;          /* TimerIRq: no answer */
  }
  rc_write(BitFramingReg, 0x00);
  if (i == 250) return 0;
  last_err = rc_read(ErrorReg);
  if (last_err & 0x1B) return 0;
  n = rc_read(FIFOLevelReg);
  if (n > 5) n = 5;
  for (i = 0; i < n; i++) buf[i] = rc_read(FIFODataReg);
  return n;
}

/* REQA + anticollision cascade level 1 -> uid[0..3]. Returns 1 if a card answered. */
static unsigned char read_card(void) {
  buf[0] = 0x26;                       /* REQA, 7 bits */
  if (transceive(1, 0x07) != 2) return 0;
  buf[0] = 0x93; buf[1] = 0x20;        /* ANTICOLLISION CL1 */
  if (transceive(2, 0x00) != 5) return 0;
  if ((buf[0] ^ buf[1] ^ buf[2] ^ buf[3]) != buf[4]) return 0;
  uid[0] = buf[0]; uid[1] = buf[1]; uid[2] = buf[2]; uid[3] = buf[3];
  return 1;
}

static unsigned char poll_card(void) {
  unsigned char ok;
  reader_on();
  ok = read_card();
  if (!ok) ok = read_card();           /* one retry */
  reader_off();
  return ok;
}

static unsigned char uid_equals(unsigned char ee) {
  return ee_read(ee) == uid[0] && ee_read(ee + 1) == uid[1] && ee_read(ee + 2) == uid[2] && ee_read(ee + 3) == uid[3];
}

static void uid_store(unsigned char ee) {
  ee_write(ee, uid[0]); ee_write(ee + 1, uid[1]); ee_write(ee + 2, uid[2]); ee_write(ee + 3, uid[3]);
}

/* ---------- actions ---------- */
static void learn_master(void) {
  unsigned char t;
  LED_ON();
  while (BUTTON_DOWN()) CLRWDT();      /* wait for release */
  delay_ms(50);
  for (t = 0; t < 60; t++) {           /* ~10 s */
    if (poll_card()) {
      uid_store(EE_MASTER);
      ee_write(EE_MASTER_OK, 0x5A);
      LED_OFF(); delay_ms(300);
      blink(3, 150, 150);
      armed = 0; absent = 0;
      return;
    }
    delay_ms(150);
  }
  LED_OFF();
}

static void on_card(void) {
#ifdef DIAG
  ee_write(0x44, uid[0]); ee_write(0x45, uid[1]); ee_write(0x46, uid[2]); ee_write(0x47, uid[3]);
#endif
  if (ee_read(EE_MASTER_OK) == 0x5A && uid_equals(EE_MASTER)) {
    motor_open();
    ee_write(EE_STATE, 0x00); locked = 0;
    blink(3, 150, 150);
  } else if (!locked) {
    uid_store(EE_UID);
    ee_write(EE_STATE, 0x01); locked = 1;
    motor_close();
    blink(1, 800, 100);
  } else if (uid_equals(EE_UID)) {
    motor_open();
    ee_write(EE_STATE, 0x00); locked = 0;
    blink(2, 150, 150);
  } else {
    blink(5, 60, 60);
  }
}

static void sleep_wdt(void) {
  CLRWDT();
  __asm sleep __endasm;
  NOP();
}

#ifdef DIAG
static __at(0x6E) volatile unsigned char diag_st;
#endif

void main(void) {
  unsigned char first;
#ifdef DIAG
  diag_st = STATUS;                     /* /TO, /PD before anything touches them */
#endif
  CLOCK_16MHZ();
  CMCON0 = 0x07; ANSEL = 0x00;
  PORTA = 0x00; PORTC = 0x00;
  /* Unused pins PA3, PC1, PC5 MUST be driven LOW: left as pulled-up inputs they ran the motor (2026-11-24).
     SPI pins are outputs only while the reader is on (see reader_on/off). */
  TRISA = 0x53;          /* in: PA0 PA1 (ISP), PA4 (MOSI, idle), PA6 (button); out: PA2 open, PA3 close, PA5, PA7 LED */
  TRISC = 0x1C;          /* in: PC2 PC3 PC4 (SPI, idle); out: PC0 buzzer, PC1, PC5 */
  WPUA = 0x40;           /* pull-up: PA6 button only (never on the ISP pins) */
  WPUC = 0x00;
  OPTION_REG = 0x08;     /* /PAPU = 0 (pull-ups on), PSA = 1 -> postscaler to WDT, 1:1 */
  T1CON = 0x31;          /* Timer1 on, 1:8, instruction clock (1 us ticks) */
  WDTCON = (0x09 << 1) | 1;   /* WDT: 16384 / 32 kHz = 0.51 s, enabled (wakes the sleep) */

  ee_write_once(EE_INIT, 0xAA);         /* FMD: write 0xAA twice to an unused cell before using EEPROM */
  ee_write_once(EE_INIT, 0xAA);
#ifdef DIAG
  ee_write(0x40, ee_read(0x40) + 1);    /* boot counter */
  ee_write(0x41, diag_st);              /* STATUS at reset: bit4 /TO (0 = WDT), bit3 /PD */
  ee_write(0x42, PCON);                 /* bit1 /POR, bit0 /BOR */
  PCON = 0x03;
#endif

  delay_ms(300);                         /* let the supply settle after battery insertion */
  reader_power_up();                     /* PA5 on (reader + motor driver), reader configured and asleep */
  delay_ms(100);
  first = 0;
  if (ee_read(EE_MAGIC) != FW_MAGIC) {  /* first boot of this firmware version: clean state, no master */
    ee_write(EE_STATE, 0x00);
    ee_write(EE_MASTER_OK, 0x00);
    ee_write(EE_MAGIC, FW_MAGIC);
    first = 1;
  }
  locked = (ee_read(EE_STATE) == 0x01);
  if (locked) motor_close(); else motor_open();   /* re-sync the bolt after a battery change */
  if (first) { blink(5, 80, 80); delay_ms(300); }   /* first boot after flashing: 5 quick flashes (seen on the ESP's power too) */
  melody();                                         /* every power-up: "ta-da" tune (the buzzer needs the batteries) */
  armed = 1; absent = 0;

  while (1) {
    if (BUTTON_DOWN()) learn_master();
    if (poll_card()) {
      absent = 0;
      if (armed) { armed = 0; on_card(); }
    } else if (++absent >= 2) {
      armed = 1; absent = 2;
    }
    sleep_wdt();
  }
}
