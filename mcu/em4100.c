/* EM4100 reader for board V2.0 (125 kHz, software). Include once ("em4100.c") after ft61f02x.h and ee.c.
   Carrier: PWM4 on PC3 (leg 5, pad C1), 125 kHz. Detector: PA2 (leg 13). Card signal: PC1 (leg 10, AN5),
   AC-coupled, ~0 V with Manchester bumps up to ~140 mV -> ADC with the internal 2 V reference.
   Needs: Timer1 at 1 us ticks (T1CON = 0x31), ANSEL bit 5 set, ADCON1 = 0x20, adc_pc1() called once.
   Read sequence (carrier on, PC1 settled): window(); if (mx - mn >= 32) { th = (mn + mx) >> 1; collect() && decode(); }
   -> id[5] = EM4100 ID (id[0] = version/customer byte). Define EM_NO_TRIES for the lean product build
   (drops the test helpers ticks(), tone(), tries() and the time accounting). */
#ifndef EM_TICK
#define EM_TICK()                     /* optional time-keeping hook */
#endif

static void us200(void) { TMR1H = 0xFF; TMR1L = 0x38; TMR1IF = 0; while (!TMR1IF) ; }

#define NHALF 255                     /* half bits per collection (127 bits: ~2 frames) */
static unsigned char hb[32];
static unsigned char nh, hp, hm;      /* half bits collected; write position (byte, mask) */
static unsigned char id[5];
static unsigned char off, pol;
static unsigned int mn, mx, th;
#ifndef EM_NO_TRIES
static unsigned int units;            /* 64 us since the carrier went on (tests only) */
static void ticks(unsigned char n) { while (n--) { TMR1H = 0; TMR1L = 0; TMR1IF = 0; while (!TMR1IF) CLRWDT(); } }  /* 65.5 ms */
static void tone(unsigned int n) { while (n--) { PORTC |= 0x10; us200(); PORTC &= ~0x10; us200(); CLRWDT(); } }  /* n x 0.4 ms */
#define UNITS(x) (units += (x))
#else
#define UNITS(x)
#endif
static void led(unsigned char on) { if (on) PORTA |= 0x10; else PORTA &= ~0x10; }

/* PWM4 registers are in bank 2 (0x112-0x117): select bank 2 by hand (SDCC never sets STATUS.6). */
static void carrier_on(void) {
  __asm
    bcf  0x03, 5
    bsf  0x03, 6
    clrf 0x16
    movlw 0x20
    movwf 0x15         ; PWM4CR0: 6-bit period, clock = 2 x Fcy / (T4CKDIV + 1)
    movlw 0x01
    movwf 0x17         ; T4CKDIV = 1 -> 8 MHz -> 125 kHz
    clrf 0x13
    clrf 0x12
    movlw 0x20
    movwf 0x14         ; PR4L = 32 -> 50 %
    movlw 0x84
    movwf 0x16         ; P4EN, TMR4ON
    bcf  0x03, 6
  __endasm;
}
static void carrier_off(void) {
  __asm
    bcf  0x03, 5
    bsf  0x03, 6
    clrf 0x16
    bcf  0x03, 6
  __endasm;
  PORTC &= ~0x08;
}

static unsigned int adc(void) {
  ADCON0 |= 0x02;
  while (ADCON0 & 0x02) ;
  return ((unsigned int)ADRESH << 8) | ADRESL;
}
static void window(void) {             /* PC1 min/max over 128 conversions (~4 ms) */
  unsigned char n;
  unsigned int v;
  mn = 0xFFFF; mx = 0;
  for (n = 0; n < 128; n++) {
    v = adc();
    if (v < mn) mn = v;
    if (v > mx) mx = v;
  }
  UNITS(64);
  EM_TICK();
  CLRWDT();
}

static const unsigned char M[8] = {1, 2, 4, 8, 16, 32, 64, 128};
static void put(unsigned char b) {
  if (nh == NHALF) return;
  if (b) hb[hp] |= hm; else hb[hp] &= ~hm;
  hm <<= 1;
  if (!hm) { hm = 1; hp++; }
  nh++;
}
static unsigned char hbit(unsigned char k) { return (hb[k >> 3] & M[k & 7]) ? 1 : 0; }

/* sample PC1 every 48 us against th (5.33 samples per Manchester half bit), ignore 1-sample glitches,
   turn runs into half bits (2..7 samples = 1, 8..14 = 2). A bad run restarts the collection.
   Returns 1 when 256 half bits are in, 0 after ~170 ms. Checked offline against the rfcap capture (sim). */
static unsigned char th8;
#define LVL() (ADRESH ? 1 : (ADRESL > th8))   /* right-justified result > th (th8 = th clipped to 255) */
static unsigned char collect(void) {
  unsigned char raw, prev, run = 0, first = 1, cand = 0;
  unsigned int n;
  nh = 0; hp = 0; hm = 1;
  th8 = th > 255 ? 255 : (unsigned char)th;
  ADCON0 |= 0x02;
  TMR1H = 0xFF; TMR1L = 0xD0; TMR1IF = 0;
  while (!TMR1IF) ;
  TMR1H = 0xFF; TMR1L = 0xD2; TMR1IF = 0;
  prev = LVL();
  ADCON0 |= 0x02;
  for (n = 0; n < 3600; n++) {
    while (!TMR1IF) ;
    TMR1H = 0xFF; TMR1L = 0xD2; TMR1IF = 0;  /* 48 us period (2 ticks of reload latency) */
    raw = LVL();
    ADCON0 |= 0x02;                          /* next conversion (29 us) runs while we work */
    CLRWDT();
    EM_TICK();
    if (raw == prev) { cand = 0; if (run < 255) run++; continue; }
    if (!cand) { cand = 1; if (run < 255) run++; continue; }   /* maybe a glitch: wait one more sample */
    cand = 0;
    run--;                                   /* the pending sample belongs to the new level */
    if (first) first = 0;                    /* first run is partial */
    else if (run >= 2 && run <= 7) put(prev);
    else if (run >= 8 && run <= 14) { put(prev); put(prev); }
    else { nh = 0; hp = 0; hm = 1; }         /* not Manchester: start over */
    prev = raw; run = 2;
    if (nh == NHALF) break;
  }
  UNITS(n - (n >> 2));                       /* 48 us samples -> 64 us units */
  return nh == NHALF;
}

static unsigned char bad;                /* set by bit() when the two half bits are equal (not Manchester) */
static unsigned char bit(unsigned char i) {
  unsigned char k = (i << 1) + off;
  unsigned char a = hbit(k);
  if (a == hbit(k + 1)) bad = 1;
  return a ^ pol;
}

/* find a full EM4100 frame: 9 ones, 10 rows of 4 data + even parity, 4 column parity bits, stop bit 0.
   Only the 64 bits of the frame itself must be clean Manchester (a glitch elsewhere does not matter). */
static unsigned char decode(void) {
  unsigned char nb, s, r, k, j, v, p, b, col;
  for (off = 0; off < 2; off++) {
    nb = (nh - off) >> 1;
    for (pol = 0; pol < 2; pol++) {
      for (s = 0; s + 64 <= nb; s++) {
        EM_TICK();
        bad = 0;
        for (k = 0; k < 9; k++) if (!bit(s + k)) break;
        if (k < 9 || bad) continue;
        col = 0; j = s + 9;
        for (r = 0; r < 10; r++) {
          v = 0; p = 0;
          for (k = 0; k < 4; k++) { b = bit(j + k); v = (v << 1) | b; p ^= b; }
          if (p != bit(j + 4)) break;
          col ^= v;
          if (r & 1) id[r >> 1] |= v; else id[r >> 1] = v << 4;
          j += 5;
        }
        if (r < 10 || bad) continue;
        v = 0;
        for (k = 0; k < 4; k++) v = (v << 1) | bit(j + k);
        if (v != col) continue;
        if (bit(j + 4) || bad) continue;     /* stop bit must be 0 */
        return 1;
      }
    }
  }
  return 0;
}

#ifndef EM_NO_TRIES
static unsigned char tries(void) {    /* carrier already on: read for up to ~300 ms */
  units = 0;
  while (units < 4700) {
    window();
    if (mx - mn < 32) continue;              /* no card signal (noise swing is ~18 steps) */
    th = (mn + mx) >> 1;
    if (collect() && decode()) return 1;
  }
  return 0;
}
#endif


static void adc_pc1(void) { ADCON0 = 0xA0 | (5 << 2) | 1; us200(); }   /* right-justified, 2 V ref, AN5, on */
