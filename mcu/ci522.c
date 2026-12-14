/* Ci522 (MFRC522 clone) bit-banged SPI on the lock board (pins found with a test program, 2026-11-24):
   NSS = PC3 (pin 5), SCK = PC2 (pin 6), MOSI = PA4 (pin 7), MISO = PC4 (pin 9). Mode 0, MSB first. */
#include "ft61f02x.h"

#define NSS  RC3
#define SCK  RC2
#define MOSI RA4
#define MISO RC4

static void spi_init(void) {
  NSS = 1; SCK = 0; MOSI = 0;
  TRISC3 = 0; TRISC2 = 0; TRISA4 = 0; TRISC4 = 1;
}

static unsigned char spi_xfer(unsigned char b) {
  unsigned char i, r = 0;
  for (i = 0; i < 8; i++) {
    MOSI = (b & 0x80) ? 1 : 0;
    b <<= 1;
    SCK = 1;
    r <<= 1;
    if (MISO) r |= 1;
    SCK = 0;
  }
  return r;
}

unsigned char rc_read(unsigned char reg) {
  unsigned char v;
  NSS = 0;
  spi_xfer(((reg << 1) & 0x7E) | 0x80);
  v = spi_xfer(0);
  NSS = 1;
  return v;
}

void rc_write(unsigned char reg, unsigned char val) {
  NSS = 0;
  spi_xfer((reg << 1) & 0x7E);
  spi_xfer(val);
  NSS = 1;
}
