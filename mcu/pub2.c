/* PUBLIC MODE firmware for the YonAnn locker lock, main board V2.0 (2025/04/9, back "YA ID002 20240715"),
 * MCU FMD FT61F023, software 125 kHz EM4100 reader (no reader chip on this board).
 *
 *   free   + any bracelet      -> remember its ID, close   (LED: 1 long)
 *   locked + same bracelet     -> open, forget             (LED: 2 short)
 *   locked + other bracelet    -> nothing                  (LED: 5 fast)
 *   any    + master card       -> open, forget             (LED: 3 short)
 *   setup button held          -> learn master card: LED on, present the card within 10 s (LED: 3 short = saved)
 *   power-up                   -> "ta-da" tune; the very first boot after flashing adds 5 quick flashes before it
 *
 * State (free/locked + ID) and the master ID live in data EEPROM, so they survive a battery change.
 * Between polls the MCU sleeps on the WDT (~0.5 s). A poll keeps the 125 kHz carrier on for ~8 ms; only when a card
 * signal is seen does it read the ID (~90 ms). Closing needs two identical reads (a misread ID would lock the owner out).
 *
 * Pins (found 2026-12-07..10): LED PA4 (1 = on), button PA5 (pressed = 1), buzzer PC4 (passive),
 * motor OPEN PC5, CLOSE PC2 (TC118AH), antenna PC3 (PWM4), detector PA2, card signal PC1 (AC-coupled, ADC 2 V ref).
 * Reader: em4100.c. Build: ./build.sh pub2  (SDCC -> tools/pic2fmd.py, FMD opcode encoding)
 */
#include "ft61f02x.h"
#include "ee.c"
#define EM_NO_TRIES
#include "em4100.c"

/* ---------- EEPROM layout (keep away from 0x00-0x0F) ---------- */
#define EE_MASTER     0x20    /* 5 bytes */
#define EE_MASTER_OK  0x25    /* 0x5A = master stored */
#define EE_STATE      0x28    /* 0x00 free, 0x01 locked */
#define EE_UID        0x29    /* 5 bytes, valid when locked */
#define EE_MAGIC      0x2F    /* = FW_MAGIC once this firmware version initialised its EEPROM layout */
#define EE_INIT       0xFE    /* FMD EEPROM wake-up quirk cell */
#define FW_MAGIC      0xC1    /* change for every release: a new version starts clean (5 flashes, master re-learn) */

#define MOTOR_MS      600
#define BUTTON_DOWN() (PORTA & 0x20)

static unsigned char locked;
static unsigned char armed;        /* 1 = the card from the last action has been taken away */
static unsigned char absent;
static unsigned char prev_id[5];

/* ---------- timing: Timer1, 1:8 prescaler, 8 MHz instruction clock -> 1 us per tick ---------- */
static void delay_ms(unsigned int ms) {
  while (ms--) {
    TMR1H = 0xFC; TMR1L = 0x18;        /* 65536 - 1000 */
    TMR1IF = 0;
    while (!TMR1IF) CLRWDT();
  }
}

/* one note on the passive buzzer (PC4): half period in us, number of full periods */
static void note(unsigned int half, unsigned int cycles) {
  unsigned int reload = (unsigned int)(0 - half);
  while (cycles--) {
    TMR1H = reload >> 8; TMR1L = reload & 0xFF; TMR1IF = 0; PORTC ^= 0x10; while (!TMR1IF) ;
    TMR1H = reload >> 8; TMR1L = reload & 0xFF; TMR1IF = 0; PORTC ^= 0x10; while (!TMR1IF) ;
    CLRWDT();
  }
  PORTC &= ~0x10;
}
static void tone_ms(unsigned int ms) { note(200, ms + ms + (ms >> 1)); }   /* 2.5 kHz */

/* "flashed OK" tune, played on every power-up: C6 E6 G6 C7 .. G6 C7 */
static void melody(void) {
  led(1);
  note(478, 157); note(379, 198); note(319, 235); note(239, 628);
  led(0); delay_ms(80); led(1);
  note(319, 188); note(239, 1046);
  led(0);
}

static void blink(unsigned char n, unsigned int on, unsigned int off) {   /* LED + beep */
  while (n--) { led(1); tone_ms(on); led(0); delay_ms(off); }
}

/* ---------- motor (TC118AH inputs: PC5 open, PC2 close; both low = stop) ---------- */
static void motor_open(void)  { PORTC |= 0x20; delay_ms(MOTOR_MS); PORTC &= ~0x20; }
static void motor_close(void) { PORTC |= 0x04; delay_ms(MOTOR_MS); PORTC &= ~0x04; }

/* ---------- reader ---------- */
/* One poll: carrier on, PC1 held low ~4 ms (kills the start-up transient), one 4 ms look for card activity,
   then up to 3 read attempts while there is activity. Returns 1 with id[] filled. */
static unsigned char poll_card(void) {
  unsigned char ok = 0, n;
  ADCON0 = 0xA0 | (5 << 2) | 1;      /* ADC on: right-justified, internal 2 V reference, AN5 = PC1 */
  PORTC &= ~0x02; TRISC &= ~0x02;    /* PC1 = output low */
  carrier_on();
  window();                          /* ~4 ms, clamped (reference settles too) */
  TRISC |= 0x02;                     /* PC1 back to analog input */
  for (n = 0; n < 3 && !ok; n++) {
    window();
    if (mx - mn < 32) break;         /* no card signal (noise swing ~18 steps, card ~70) */
    th = (mn + mx) >> 1;
    if (collect() && decode()) ok = 1;
  }
  carrier_off();
  ADCON0 = 0;                        /* ADC off while sleeping */
  return ok;
}

static unsigned char id_equals_ee(unsigned char ee) {
  unsigned char k;
  for (k = 0; k < 5; k++) if (ee_read(ee + k) != id[k]) return 0;
  return 1;
}
static void id_store(unsigned char ee) {
  unsigned char k;
  for (k = 0; k < 5; k++) ee_write(ee + k, id[k]);
}

/* the same ID twice in a row (used before closing: never lock with a misread ID) */
static unsigned char confirm_card(void) {
  unsigned char k;
  for (k = 0; k < 5; k++) prev_id[k] = id[k];
  if (!poll_card()) return 0;
  for (k = 0; k < 5; k++) if (prev_id[k] != id[k]) return 0;
  return 1;
}

/* ---------- actions ---------- */
static void learn_master(void) {
  unsigned char t;
  led(1);
  while (BUTTON_DOWN()) CLRWDT();      /* wait for release */
  delay_ms(50);
  for (t = 0; t < 60; t++) {           /* ~10 s */
    if (poll_card() && confirm_card()) {
      id_store(EE_MASTER);
      ee_write(EE_MASTER_OK, 0x5A);
      led(0); delay_ms(300);
      blink(3, 150, 150);
      armed = 0; absent = 0;
      return;
    }
    delay_ms(60);
  }
  led(0);
}

static void on_card(void) {
  if (ee_read(EE_MASTER_OK) == 0x5A && id_equals_ee(EE_MASTER)) {
    motor_open();
    ee_write(EE_STATE, 0x00); locked = 0;
    blink(3, 150, 150);
  } else if (!locked) {
    if (!confirm_card()) { armed = 1; return; }   /* unsure read: do nothing, try again next poll */
    id_store(EE_UID);
    ee_write(EE_STATE, 0x01); locked = 1;
    motor_close();
    blink(1, 800, 100);
  } else if (id_equals_ee(EE_UID)) {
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

void main(void) {
  unsigned char first;
  CLOCK_16MHZ();
  PORTA = 0x00; PORTC = 0x00;
  TRISA = 0xEF;          /* out: PA4 LED; in: PA0 PA1 (ISP), PA2 PA3 (analog), PA5 button, PA6 PA7 */
  TRISC = 0x03;          /* out: PC2 close, PC3 antenna, PC4 buzzer, PC5 open (all low); in: PC0, PC1 (card signal) */
  WPUA = 0x00;           /* no pull-ups: the button has an external pull-down (a pull-up would only waste current) */
  WPUC = 0x00; WPD = 0x00;
  ANSEL = 0x3F;          /* AN0..AN5 analog: PA0 PA1 PA2 PA3 PC0 PC1 (no floating digital inputs) */
  CMCON0 = 0x07;         /* comparators off */
  ADCON1 = 0x20;         /* ADC clock = SysClk / 32 = 500 kHz */
  OPTION_REG = 0x88;     /* /PAPU = 1 (pull-ups off), PSA = 1 -> postscaler to WDT, 1:1 */
  T1CON = 0x31;          /* Timer1 on, 1:8, instruction clock (1 us ticks) */
  WDTCON = (0x09 << 1) | 1;   /* WDT: 16384 / 32 kHz = 0.51 s, enabled (wakes the sleep) */

  ee_write_once(EE_INIT, 0xAA);         /* FMD: write 0xAA twice to an unused cell before using EEPROM */
  ee_write_once(EE_INIT, 0xAA);

  delay_ms(300);                         /* let the supply settle after battery insertion */
  first = 0;
  if (ee_read(EE_MAGIC) != FW_MAGIC) {  /* first boot of this firmware version: clean state, no master */
    ee_write(EE_STATE, 0x00);
    ee_write(EE_MASTER_OK, 0x00);
    ee_write(EE_MAGIC, FW_MAGIC);
    first = 1;
  }
  locked = (ee_read(EE_STATE) == 0x01);
  if (locked) motor_close(); else motor_open();   /* re-sync the bolt after a battery change */
  if (first) { blink(5, 80, 80); delay_ms(300); }
  melody();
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
