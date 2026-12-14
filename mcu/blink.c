/* Smallest useful test: blink an LED on PA4 (pin 7), 3 s on, 3 s off. Timer1 does the timing.
   On the YonAnn V2.0 lock board PA4 is the front panel LED. For another pin change TRISA/PORTA.
   Build: ./build.sh blink   Flash: python3 ../tools/fmdflash.py --hex build/blink.fmd.hex */
#include "ft61f02x.h"
static void ticks(unsigned char n) { while (n--) { TMR1H = 0; TMR1L = 0; TMR1IF = 0; while (!TMR1IF) CLRWDT(); } }
void main(void) {
  CLOCK_16MHZ();
  CMCON0 = 0x07; ANSEL = 0x00;
  PORTA = 0; PORTC = 0;
  TRISA = 0xFF & ~0x10; TRISC = 0x3F;     /* PA4 output only */
  T1CON = 0x31;
  while (1) { PORTA = 0x10; ticks(46); PORTA = 0; ticks(46); }
}
