/* DATA EEPROM for FT61F02x. Individual writes occasionally fail on this chip (seen 2026-11-24),
   so ee_write() verifies by reading back and retries. Avoid addresses 0x00-0x0F (flaky via ISP). */
#include "ft61f02x.h"

unsigned char ee_read(unsigned char addr) {
  EEADR = addr;
  EECON1 |= 1;                   /* RD */
  return EEDAT;
}

static void ee_write_once(unsigned char addr, unsigned char data) {
  unsigned int t;
  EEIF = 0;
  EEADR = addr;
  EEDAT = data;
  EECON1 = 0x34;                 /* WREN3/2/1 */
  EECON2 |= 1;                   /* WR */
  for (t = 0; t < 20000; t++) { CLRWDT(); if (EEIF) break; }
  for (t = 0; t < 2000; t++) CLRWDT();      /* small recovery gap */
}

unsigned char ee_write(unsigned char addr, unsigned char data) {   /* returns 1 if verified */
  unsigned char tries;
  for (tries = 0; tries < 6; tries++) {
    if (ee_read(addr) == data) return 1;
    ee_write_once(addr, data);
  }
  return ee_read(addr) == data;
}
