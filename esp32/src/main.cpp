// FMD (Fremont Micro Devices) FT61F02x ISP programmer for ESP32-S3 and classic ESP32.
// https://github.com/TeaFaris/fmd-ft61f02x-programmer
//
// Target: FT61F023 / FT61F02x, 4 wires, no VPP:
//   pin 1  VDD     <- ESP PIN_VDD (+ VDD_EXTRA in parallel). The ESP powers the target, no other supply!
//   pin 16 GND     <- ESP GND
//   pin 15 ISPCLK  <- ESP PIN_CLK  (PA0)
//   pin 14 ISPDAT  <- ESP PIN_DAT  (PA1, the chip only pulls it low when it answers, the ESP keeps a pull-up)
//   On the YonAnn locker lock boards these are the holes L1 (CLK), L2 (DAT), L4 (GND), L5 (VDD).
//
// Protocol, decoded from the official FMD-Link V2.7 programmer firmware (FT61F02x = chip type 3):
//   bits LSB first, the chip samples DAT on the rising CLK edge, the host reads DAT while CLK is high
//   entry : VDD on, 3.2 ms, ONE 16-bit key 0x1CA3, 80 ms (the double key is for newer FMD chips)
//   frames: exec  = 5-bit opcode
//           write = 5-bit opcode + 8-bit data + 1 dummy bit (0)
//           read  = 5-bit opcode + 8 bits from the chip + 1 dummy bit
//   opcodes: 01 latch, 02 erase, 04 address reset, 05 address +1, 06 start, 07 end,
//            08 data low, 09 data high, 0A mode, 0C read low 7 bits, 0D read high 7 bits
//   modes : 20 read PROM, 30 write PROM, 21/31 read/write UCFG, 23 read EEPROM,
//           22/25/26/29/2A read FCFG (factory calibration: never written by this tool)
//   bank  : A<-24, 9<-1A, 8<-data, exec 6
//   erase : A<-20, bank(08), exec 4, A<-area, exec 2, 50 ms, exec 7   (area 30 = PROM, 31 = UCFG and PROM)
//   write : per word A<-area, 9<-w>>7, 8<-w&7F, exec 1, exec 6, 2 x 1.5 ms, exec 7, exec 5
//   code protection = UCFG0 bit 6 (CPB, 0 = protected). A protected chip reads back as data | 0x0F9F.
//   Erasing the UCFG area removes the protection (and the old program with it).
//   Details: docs/how-it-works.md
//
// Many single-letter commands below were only used while decoding the protocol (see help()).
// For normal use you need: D (read), P (program an image from tools/fmdflash.py), F then H (unprotect),
// * or the BOOT button (YonAnn lock auto flash), # (detect lock board), B (reboot ESP into download mode).

#include <Arduino.h>
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "soc/rtc_cntl_reg.h"
#include <Preferences.h>
#include "driver/rtc_io.h"
#include "lock_image.h"
#include "soc/gpio_reg.h"
#include "soc/soc.h"

namespace {

// ---- board pin maps (one source for both programmer boards) ----
#if CONFIG_IDF_TARGET_ESP32S3
// ESP32-S3 DevKit (CH343 USB, RGB LED on GPIO48)
constexpr gpio_num_t PIN_VDD = GPIO_NUM_4;
// Extra VDD pins driven in parallel for more programming current; wire them to the SAME point (hole L5).
constexpr gpio_num_t VDD_EXTRA[] = {GPIO_NUM_7, GPIO_NUM_15, GPIO_NUM_16, GPIO_NUM_17};
constexpr gpio_num_t PIN_CLK = GPIO_NUM_5;
constexpr gpio_num_t PIN_DAT = GPIO_NUM_6;
constexpr gpio_num_t PIN_SENSE = GPIO_NUM_7;     // ADC input, wired to L5 too: battery detection / VDD monitor
constexpr gpio_num_t PIN_PROBE = GPIO_NUM_8;      // '^' frequency probe input (3.3 V max!)
#define BOARD_NAME "ESP32-S3"
#define WIRING_TEXT "GPIO4+GPIO7->L5 (VDD), GPIO5->L1 (CLK), GPIO6->L2 (DAT), GND->L4"
#else
// Classic ESP32 DevKit (ESP32-WROOM, CP2102 USB, blue LED on GPIO2). GPIO6..11 = flash: never use.
// All lock wires come from 4 neighbouring pins of one header: D32 D33 D25 D26 (+ GND).
constexpr gpio_num_t PIN_VDD = GPIO_NUM_33;
constexpr gpio_num_t VDD_EXTRA[] = {GPIO_NUM_32};
constexpr gpio_num_t PIN_CLK = GPIO_NUM_25;
constexpr gpio_num_t PIN_DAT = GPIO_NUM_26;
constexpr gpio_num_t PIN_SENSE = GPIO_NUM_32;    // ADC1_CH4
constexpr gpio_num_t PIN_STATUS_LED = GPIO_NUM_2;
constexpr gpio_num_t PIN_PROBE = GPIO_NUM_27;     // '^' frequency probe input (3.3 V max!)
#define BOARD_NAME "ESP32 (classic)"
#define WIRING_TEXT "D32+D33->L5 (VDD), D25->L1 (CLK), D26->L2 (DAT), GND->L4"
#endif
constexpr int VDD_EXTRA_N = sizeof(VDD_EXTRA) / sizeof(VDD_EXTRA[0]);

constexpr uint8_t OP_ADDR_RESET = 0x04;
constexpr uint8_t OP_ADDR_INC   = 0x05;
constexpr uint8_t OP_MODE       = 0x0A;
constexpr uint8_t OP_READ_LO    = 0x0C;
constexpr uint8_t OP_READ_HI    = 0x0D;
constexpr uint8_t MODE_READ_FLASH = 0x20;

constexpr uint8_t OP_LATCH = 0x01;
constexpr uint8_t OP_ERASE = 0x02;
constexpr uint8_t OP_START = 0x06;
constexpr uint8_t OP_END   = 0x07;
constexpr uint8_t OP_LSB   = 0x08;
constexpr uint8_t OP_MSB   = 0x09;

struct Params {
  bool writeOnFalling = false;  // false: target samples DAT on rising CLK edge (newer finding)
  bool sampleAfterFall = false; // read: sample after falling edge (true) or before it (false)
  // FT61F02x (FMD-Link chip type 3) uses the SINGLE key + 80 ms entry (decoded from FMD-Link fw).
  // The double key is for newer chips; on FT61F02x the 2nd key is parsed as opcode 0x03 + data 0xE5.
  bool doubleKey = false;
  uint32_t entryDelayUs = 3200; // delay from VDD-good to first key bit
  uint32_t halfUs = 5;          // half clock period -> 100 kHz
  bool pullUpDat = true;        // DAT bias while target should drive it
};

Params P;
uint32_t offMs = 2000;  // power-off time before each entry (board must fully reset)
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

inline void clk(int v) { gpio_set_level(PIN_CLK, v); }
inline void datOut(int v) { gpio_set_level(PIN_DAT, v); }
inline void dly() { esp_rom_delay_us(P.halfUs); }

void datDrive() { gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT_OUTPUT); }

void datRelease() {
  gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT);
  if (P.pullUpDat) { gpio_pullup_en(PIN_DAT); gpio_pulldown_dis(PIN_DAT); }
  else             { gpio_pulldown_en(PIN_DAT); gpio_pullup_dis(PIN_DAT); }
}

void sendBit(int b) {
  if (P.writeOnFalling) {  // data valid around the falling edge
    clk(1); datOut(b); dly(); clk(0); dly();
  } else {                 // data valid around the rising edge
    datOut(b); dly(); clk(1); dly(); clk(0);
  }
}

int recvBit() {
  int v;
  clk(1); dly();
  if (!P.sampleAfterFall) { v = gpio_get_level(PIN_DAT); clk(0); dly(); }
  else                    { clk(0); dly(); v = gpio_get_level(PIN_DAT); }
  return v;
}

void sendBits(uint32_t v, int n) { for (int i = 0; i < n; i++) sendBit((v >> i) & 1); }

void opExec(uint8_t op) { datDrive(); sendBits(op, 5); datOut(0); }

uint32_t modeDelayUs = 100;  // official FMD-Link waits 100 us after every mode write (newer chip group)

void opWrite(uint8_t op, uint8_t data) {
  datDrive(); sendBits(op, 5); sendBits(data, 8); sendBit(0); datOut(0);
  if (op == 0x0A && modeDelayUs) esp_rom_delay_us(modeDelayUs);
}

uint8_t opRead(uint8_t op) {
  datDrive(); sendBits(op, 5);
  datRelease();
  uint8_t v = 0;
  for (int i = 0; i < 8; i++) v |= (recvBit() & 1) << i;
  recvBit();  // dummy bit, target frees DAT
  datDrive(); datOut(0);
  return v;
}

void allLow() {
  datDrive(); datOut(0); clk(0);
}

void vddDrive(int level) {
  // (re)make the L5 pins outputs every time: the idle/battery states release them as inputs
  gpio_set_direction(PIN_VDD, GPIO_MODE_INPUT_OUTPUT);
  for (int i = 0; i < VDD_EXTRA_N; i++) gpio_set_direction(VDD_EXTRA[i], GPIO_MODE_OUTPUT);
  gpio_set_level(PIN_VDD, level);
  for (int i = 0; i < VDD_EXTRA_N; i++) gpio_set_level(VDD_EXTRA[i], level);
}

void powerOff() {
  allLow();
  vddDrive(0);
}

// Returns microseconds from VDD switch-on until the VDD pad reads logic high (rail > ~2.5 V).
bool clkHighOn = false;  // 'z': hold CLK high at power-on so a running firmware is halted (debug-step) before the key
int32_t powerOnWait() {
  allLow();
  if (clkHighOn) clk(1);
  const int64_t t0 = esp_timer_get_time();
  vddDrive(1);
  while (!gpio_get_level(PIN_VDD)) {
    if (esp_timer_get_time() - t0 > 100000) return -1;
  }
  return (int32_t)(esp_timer_get_time() - t0);
}

bool enterProg(int32_t* rampUs) {
  powerOff();
  delay(offMs);  // let the board's capacitors discharge so the MCU really resets
  portENTER_CRITICAL(&mux);
  const int32_t ramp = powerOnWait();
  if (ramp >= 0) {
    esp_rom_delay_us(P.entryDelayUs);
    datDrive();
    if (clkHighOn) { clk(0); esp_rom_delay_us(20); }
    sendBits(0x1CA3, 16);
    if (P.doubleKey) {
      esp_rom_delay_us(3200);
      sendBits(0x1CA3, 16);
    }
    datOut(0);
  }
  portEXIT_CRITICAL(&mux);
  if (rampUs) *rampUs = ramp;
  if (ramp < 0) return false;
  if (P.doubleKey) { delay(10); opWrite(OP_MODE, MODE_READ_FLASH); delay(70); }
  else delay(80);
  return true;
}

// Read-only block read. Allowed modes: 0x20 flash, 0x21 UCFG, 0x22/0x25/0x26/0x29/0x2A FCFG.
void readBlock(uint8_t mode, uint16_t* words, int n) {
  if ((mode & 0xF0) != 0x20) return;  // never select a 0x3x (write) mode
  opWrite(OP_MODE, mode);
  opExec(OP_ADDR_RESET);
  for (int i = 0; i < n; i++) {
    const uint8_t hi = opRead(OP_READ_HI) & 0x7F;
    const uint8_t lo = opRead(OP_READ_LO) & 0x7F;
    words[i] = (uint16_t(hi) << 7) | lo;
    opExec(OP_ADDR_INC);
  }
}

void readFlash(uint16_t* words, int n) {
  opWrite(OP_MODE, MODE_READ_FLASH);
  opExec(OP_ADDR_RESET);
  for (int i = 0; i < n; i++) {
    const uint8_t hi = opRead(OP_READ_HI) & 0x7F;
    const uint8_t lo = opRead(OP_READ_LO) & 0x7F;
    words[i] = (uint16_t(hi) << 7) | lo;
    opExec(OP_ADDR_INC);
  }
}

void printParams() {
  Serial.printf("params: write-edge=%s read-sample=%s key=%s entry-delay=%uus clk-half=%uus\n",
                P.writeOnFalling ? "falling" : "rising", P.sampleAfterFall ? "after-fall" : "before-fall",
                P.doubleKey ? "double" : "single", (unsigned)P.entryDelayUs, (unsigned)P.halfUs);
}

void printWords(const char* tag, const uint16_t* w, int n) {
  Serial.printf("  %-9s", tag);
  for (int i = 0; i < n; i++) Serial.printf(" %04X", w[i]);
  Serial.println();
}

bool allSame(const uint16_t* w, int n) {
  for (int i = 1; i < n; i++) if (w[i] != w[0]) return false;
  return true;
}

// One attempt: two reads with DAT pulled up (target output is open-drain-like: it only pulls
// bits low, so a pull-down hides it). No target -> every word reads 0x3FFF.
int attempt(bool verbose) {
  constexpr int N = 16;
  uint16_t a[N], b[N];
  int32_t ramp = -1;

  P.pullUpDat = true;
  if (!enterProg(&ramp)) { Serial.println("  VDD never reached logic high (board draws too much?)"); powerOff(); return -1; }
  readFlash(a, N);
  if (!enterProg(nullptr)) { powerOff(); return -1; }
  readFlash(b, N);
  powerOff();

  const bool match = memcmp(a, b, sizeof a) == 0;
  bool all3fff = true;
  for (int i = 0; i < N; i++) if (a[i] != 0x3FFF) all3fff = false;
  const int score = !match ? 0 : all3fff ? 1 : 3;
  if (verbose || score == 3) {
    printParams();
    Serial.printf("  VDD ramp %d us\n", (int)ramp);
    printWords("read 1", a, N);
    printWords("read 2", b, N);
    Serial.printf("  verdict: %s\n", score == 3 ? "TARGET ANSWERS (two reads match, not blank)"
                                   : score == 1 ? "all 3FFF: no answer (or blank chip)"
                                                : "reads differ: unstable link");
  }
  return score;
}

void autoScan() {
  const uint32_t delays[] = {300, 1000, 3200, 6000};
  const uint32_t halves[] = {5, 20};
  int best = 0;
  Params bestP = P;
  Serial.println("=== auto scan (read-only) ===");
  for (uint32_t h : halves)
    for (int key = 1; key >= 0; key--)
      for (uint32_t d : delays)
        for (int we = 0; we < 2; we++)
          for (int sa = 0; sa < 2; sa++) {
            P.halfUs = h; P.doubleKey = key; P.entryDelayUs = d;
            P.writeOnFalling = we; P.sampleAfterFall = sa;
            const int s = attempt(false);
            Serial.print(s == 3 ? '!' : s == 1 ? '-' : s < 0 ? 'X' : '.');
            if (s > best) { best = s; bestP = P; }
            if (s == 3) { Serial.println(); attempt(true); }
          }
  Serial.println();
  P = bestP;
  Serial.printf("=== scan done, best score %d ===\n", best);
  printParams();
}

// Dump flash start, UCFG and every FCFG read mode with the current params (chip ID hunt).
void identify() {
  struct { uint8_t mode; const char* name; int n; } blocks[] = {
      {0x20, "flash", 32}, {0x21, "UCFG", 16}, {0x22, "FCFG22", 16}, {0x25, "FCFG25", 16},
      {0x26, "FCFG26", 16}, {0x29, "FCFG29", 16}, {0x2A, "FCFG2A", 16}};
  uint16_t w[32];
  printParams();
  for (auto& b : blocks) {
    if (!enterProg(nullptr)) { Serial.println("  power-up failed"); break; }
    readBlock(b.mode, w, b.n);
    powerOff();
    printWords(b.name, w, b.n);
  }
}

// Read 4096 words and find the address wrap period -> program memory size.
void memSize() {
  static uint16_t w[4096];
  if (!enterProg(nullptr)) { Serial.println("  power-up failed"); return; }
  readBlock(MODE_READ_FLASH, w, 4096);
  powerOff();
  for (int base = 0; base < 4096; base += 512) {
    Serial.printf("  %04X:", base);
    for (int i = 0; i < 8; i++) Serial.printf(" %04X", w[base + i]);
    Serial.println();
  }
  const int periods[] = {512, 1024, 2048};
  for (int p : periods) {
    bool same = true;
    for (int i = 0; i + p < 4096; i++) if (w[i] != w[i + p]) { same = false; break; }
    if (same) { Serial.printf("  address wraps every %d words -> program memory = %dK words\n", p, p / 1024 ? p / 1024 : 0); return; }
  }
  Serial.println("  no wrap within 4096 words (memory >= 4K or reads unstable)");
}

// ---------- stage 2: erase / write (DESTRUCTIVE) ----------

// FCFG 0x29 (factory info block) is never erased: a non-blank word 0 proves we are in prog mode.
bool entryOk() {
  uint16_t w;
  readBlock(0x29, &w, 1);
  return w != 0x3FFF;
}

bool enterChecked() {
  for (int i = 0; i < 4; i++) {
    if (enterProg(nullptr) && entryOk()) return true;
    powerOff();
  }
  Serial.println("  could not enter programming mode (4 tries)");
  return false;
}

uint8_t bankReg = 0x1A;     // bank-select register: 0x1A or 0xFA depending on chip family
bool unlock56 = false;      // send mode 0x56 before erase (seen before writes in the 2020 decode)
uint32_t eraseMs = 50;

void bankSelect(uint8_t mode, uint8_t val) {
  opWrite(OP_MODE, mode);
  opWrite(OP_MSB, bankReg);
  opWrite(OP_LSB, val);
  opExec(OP_START);
}

uint8_t sfrRead(uint8_t addr) {
  opWrite(OP_MODE, 0x52);
  opWrite(OP_MSB, addr);
  return opRead(OP_READ_HI);
}

void fmdErase();

// Write words starting at address 0 (program memory).
uint32_t sweepArmedMs = 0;
uint8_t wrSelMode = 0x24;   // write preamble area-select mode
uint8_t wrSelData = 0x00;
uint32_t wrDelayUs = 1500;
int wrSplit = 0;   // 0:hi7/lo7  1:hi6/lo8(byte)  2:lo8/hi6 swapped  3:hi7/lo7 MSB-first data
int wrPulses = 1;  // program pulses per word
bool wrRelatch = false; // re-send data before each extra pulse

void latchData(uint16_t w) {
  switch (wrSplit) {
    case 1: opWrite(OP_MSB, (w >> 8) & 0x3F); opWrite(OP_LSB, w & 0xFF); break;
    case 2: opWrite(OP_MSB, w & 0xFF);        opWrite(OP_LSB, (w >> 8) & 0x3F); break;
    case 3: opWrite(OP_LSB, w & 0x7F);        opWrite(OP_MSB, (w >> 7) & 0x7F); break;
    default: opWrite(OP_MSB, (w >> 7) & 0x7F); opWrite(OP_LSB, w & 0x7F); break;
  }
}

// Column probe: write ONE word at addr0 with raw msb/lsb latch values, read it back.
// Tests whether low bits of the data param select which flash bits program.
uint16_t writeWord0Raw(uint8_t msb, uint8_t lsb) {
  if (!enterChecked()) return 0xFFFF;
  fmdErase();
  powerOff();
  if (!enterChecked()) return 0xFFFF;
  opWrite(OP_MODE, 0x56);
  opWrite(OP_MODE, 0x20);
  bankSelect(wrSelMode, wrSelData);
  opExec(OP_ADDR_RESET);
  opWrite(OP_MODE, 0x30);
  opWrite(OP_MSB, msb);
  opWrite(OP_LSB, lsb);
  opExec(OP_LATCH);
  opExec(OP_START);
  esp_rom_delay_us(wrDelayUs);
  opExec(OP_END);
  powerOff();
  if (!enterChecked()) return 0xFFFF;
  uint16_t w;
  readBlock(MODE_READ_FLASH, &w, 1);
  powerOff();
  return w;
}

void colProbe() {
  Serial.println("col probe: msb=00, lsb=00..1F (data bits 5,6 stay 0)");
  for (uint8_t p = 0; p <= 0x1F; p++) {
    uint16_t w = writeWord0Raw(0x00, p);
    Serial.printf("  lsb=%02X -> word0=%04X cleared=%04X\n", p, w, 0x3FFF ^ w);
  }
}

// Column test: does repeating the data latch (0x01) N times before the write pulse (0x06)
// program MORE bits? If flash clears grow with N, the chip writes 2-bit columns per latch.
void colCountProbe() {
  Serial.println("latch-count probe: write word0, latch(msb=00,lsb=00) x N, then program");
  for (int n = 1; n <= 8; n++) {
    if (!enterChecked()) return;
    fmdErase();
    powerOff();
    if (!enterChecked()) return;
    opWrite(OP_MODE, 0x56);
    opWrite(OP_MODE, 0x20);
    bankSelect(wrSelMode, wrSelData);
    opExec(OP_ADDR_RESET);
    opWrite(OP_MODE, 0x30);
    for (int k = 0; k < n; k++) {
      opWrite(OP_MSB, 0x00);
      opWrite(OP_LSB, 0x00);
      opExec(OP_LATCH);
    }
    opExec(OP_START);
    esp_rom_delay_us(wrDelayUs);
    opExec(OP_END);
    powerOff();
    if (!enterChecked()) return;
    uint16_t w;
    readBlock(MODE_READ_FLASH, &w, 1);
    powerOff();
    Serial.printf("  latches=%d -> word0=%04X cleared=%04X\n", n, w, 0x3FFF ^ w);
  }
}

// Write unlock preamble. Decoded from the official FMD-Link V2.7 firmware (v2.8.8):
//   0 = socram 2020 decode: A<-0x56
//   1 = FMD-Link "group 2" chips: A<-0x50, exec 4, A<-0x57   (bank register 0xFA)
//   2 = FMD-Link "group 1" chips: exec 4, A<-0x56             (bank register 0x1A)
int wrUnlock = 2;

void writeUnlock() {
  switch (wrUnlock) {
    case 1: opWrite(OP_MODE, 0x50); opExec(OP_ADDR_RESET); opWrite(OP_MODE, 0x57); break;
    case 2: opExec(OP_ADDR_RESET); opWrite(OP_MODE, 0x56); break;
    default: opWrite(OP_MODE, 0x56); break;
  }
}

void fmdWriteFrom0(const uint16_t* words, int n) {
  writeUnlock();
  opWrite(OP_MODE, 0x20);
  bankSelect(wrSelMode, wrSelData);
  opExec(OP_ADDR_RESET);
  for (int i = 0; i < n; i++) {
    const uint16_t w = words[i];
    opWrite(OP_MODE, 0x30);
    latchData(w);
    opExec(OP_LATCH);
    for (int p = 0; p < wrPulses; p++) {
      if (wrRelatch && p > 0) { opWrite(OP_MODE, 0x30); latchData(w); opExec(OP_LATCH); }
      opExec(OP_START);
      esp_rom_delay_us(wrDelayUs);
      opExec(OP_END);
    }
    opExec(OP_ADDR_INC);
  }
}

void fmdErase() {
  // Early research variant (the real sequence is eraseArea() below).
  if (unlock56) opWrite(OP_MODE, 0x56);
  opWrite(OP_MODE, 0x20);
  bankSelect(0x25, 0x08);
  opExec(OP_ADDR_RESET);
  opWrite(OP_MODE, 0x30);
  opExec(OP_ERASE);
  delay(eraseMs);
  opExec(OP_END);
}

void writeSweep() {
  if (sweepArmedMs == 0 || millis() - sweepArmedMs > 10000) { sweepArmedMs = 0; Serial.println("not armed (send Z first)"); return; }
  sweepArmedMs = 0;
  static const uint16_t pat[8] = {0x1234, 0x2AAA, 0x1555, 0x0F0F, 0x30F0, 0x0001, 0x2000, 0x3FFE};
  const uint8_t sm[] = {0x24, 0x25, 0x20};
  const uint8_t sd[] = {0x00, 0x08};
  const uint32_t dl[] = {1500, 3000, 6000};
  uint16_t f[8];
  int tried = 0, bestBits = 99;
  for (uint8_t m : sm) for (uint8_t d : sd) for (uint32_t t : dl) {
    wrSelMode = m; wrSelData = d; wrDelayUs = t;
    if (!enterChecked()) return;
    fmdErase(); powerOff();
    if (!enterChecked()) return;
    fmdWriteFrom0(pat, 8);
    powerOff();
    if (!enterChecked()) return;
    readBlock(MODE_READ_FLASH, f, 8);
    powerOff();
    tried++;
    int wrong = 0;
    for (int i = 0; i < 8; i++) if (f[i] != pat[i]) wrong++;
    Serial.printf("  sel=%02X data=%02X dly=%uus -> %d/8 wrong", m, d, (unsigned)t, wrong);
    if (wrong == 0) { Serial.println("  *** WRITE OK ***"); printWords("got", f, 8); return; }
    if (wrong < bestBits) { bestBits = wrong; }
    Serial.println();
    printWords("  got", f, 8);
  }
  Serial.printf("write sweep done, %d combos, best %d/8 wrong\n", tried, bestBits);
}

// ---------- official FT61F02x sequences (decoded from FMD-Link fw + FMDProgrammer DCData/FT61F02X.bin) ----------
// Bank select: A<-0x24, 9<-0x1A, 8<-data, exec 6.   data 0x08 = whole array, 0x00 = one row.
// Erase:  A<-0x20, banksel(data), exec 4, A<-area, exec 2, wait, exec 7.
// Write:  exec 4, A<-0x56, A<-0x20, banksel(0), exec 4; per word A<-area, 9<-hi7, 8<-lo7, exec1, exec6, wait, exec7, exec5.
// Only areas 0x30 (PROM) and 0x31 (UCFG) are ever allowed here. FCFG areas are never touched.
bool areaAllowed(uint8_t area) { return area == 0x30 || area == 0x31; }

void banksel(uint8_t data) {
  opWrite(OP_MODE, 0x24); opWrite(OP_MSB, 0x1A); opWrite(OP_LSB, data); opExec(OP_START);
}

void eraseArea(uint8_t area, uint8_t bankData) {
  if (!areaAllowed(area)) return;
  opWrite(OP_MODE, 0x20);
  banksel(bankData);
  opExec(OP_ADDR_RESET);
  opWrite(OP_MODE, area);
  opExec(OP_ERASE);
  delay(eraseMs);
  opExec(OP_END);
}

// Write n words starting at word address `start` (address counter advanced with exec 5).
void writeAreaAt(uint8_t area, int start, const uint16_t* w, int n) {
  if (!areaAllowed(area)) return;
  opExec(OP_ADDR_RESET);
  opWrite(OP_MODE, 0x56);
  opWrite(OP_MODE, 0x20);
  banksel(0x00);
  opExec(OP_ADDR_RESET);
  for (int i = 0; i < start; i++) opExec(OP_ADDR_INC);
  for (int i = 0; i < n; i++) {
    if (w[i] != 0x3FFF) {  // blank words are skipped, like the official tool
      opWrite(OP_MODE, area);
      opWrite(OP_MSB, (w[i] >> 7) & 0x7F);
      opWrite(OP_LSB, w[i] & 0x7F);
      opExec(OP_LATCH);
      opExec(OP_START);
      esp_rom_delay_us(3000);  // FCFG delays 0x0515: 1.5 ms, done twice by FMD-Link
      opExec(OP_END);
    }
    opExec(OP_ADDR_INC);
  }
}

void writeArea(uint8_t area, const uint16_t* w, int n) { writeAreaAt(area, 0, w, n); }

void dumpWide(const char* title) {
  uint16_t f[64], u[16];
  Serial.println(title);
  if (!enterChecked()) return;
  readBlock(MODE_READ_FLASH, f, 64);
  readBlock(0x21, u, 16);
  powerOff();
  for (int r = 0; r < 64; r += 16) { char t[16]; snprintf(t, sizeof t, "flash%02d", r); printWords(t, f + r, 16); }
  printWords("UCFG", u, 16);
}

void fullEraseProm() {
  if (!enterChecked()) return;
  eraseArea(0x30, 0x08);
  powerOff();
  dumpWide("--- after full PROM erase (bank 0x08) ---");
}

// UCFG as read from a stock (factory programmed) YonAnn lock chip.
const uint16_t UCFG_STOCK[12] = {0x0084, 0x01BA, 0x0CF3, 0x08FF, 0x01FF, 0x03FF, 0x00FF, 0x00EB, 0x0FFC, 0x0FC0, 0x00FF, 0x00FF};
// Config words 0..3 to write (low byte = options, bits 8..11 = checksum nibbles, ignored with CSUM off).
//   0x00D4: FOSC=INTOSCIO, WDT off, PWRT off, MCLR off, CP off (bit 6 = 1), CPD off
// Minimal change vs stock (84 BA F3 FF): CPB off (w0 bit6), CSUMENB off (w1 bit6). Rest = stock.
// w1 bits1:0 LVREN = 3 (LVR off): with LVR on, the lock's reader antenna dip caused brown-out reset loops
const uint16_t UCFG_TARGET[4] = {0x00C4, 0x01FB, 0x0CF3, 0x08FF};
uint32_t ucfgArmedMs = 0;

void eraseUcfg() {
  if (ucfgArmedMs == 0 || millis() - ucfgArmedMs > 10000) { ucfgArmedMs = 0; Serial.println("not armed (send F first)"); return; }
  ucfgArmedMs = 0;
  // Atomic: read UCFG, erase UCFG (+PROM), rewrite it at once in the SAME session (never power-cycle
  // with a blank UCFG). Words 4..11 are THIS chip's own values (possibly per-chip trims) and are kept;
  // words 0..3 become UCFG_TARGET (CP off, CSUM off, LVR off, rest as stock).
  uint16_t u[16];
  if (!enterChecked()) return;
  readBlock(0x21, u, 16);
  printWords("UCFG now", u, 16);
  bool blank = true; for (int i = 0; i < 12; i++) if (u[i] != 0x3FFF) blank = false;
  if (blank) { powerOff(); Serial.println("refusing: UCFG reads blank (no chip / bad contact?)"); return; }
  uint16_t w[12];
  memcpy(w, u, sizeof w);
  memcpy(w, UCFG_TARGET, sizeof UCFG_TARGET);
  printWords("will write", w, 12);
  eraseArea(0x31, 0x08);  // array erase (FMD-Link 0x80078bc, bank 8); also erases PROM
  writeArea(0x31, w, 12);
  powerOff();
  dumpWide("--- after UCFG erase+rewrite ---");
}

// Official FMD-Link "erase chip" for FT61F02x (offline Erase menu, fw 0x80075c8, chip type 3):
//   A<-0x56, banksel(0x0A), A<-0x3F, exec 2, exec 6, 50 ms, exec 7.
// Clears PROM + UCFG (and the code protection, UCFG0 bit 6). FMD runs it with no FCFG backup, so FCFG
// is not touched; we still compare all FCFG blocks before/after against the stock copy.
const uint8_t FCFG_MODES[5] = {0x22, 0x25, 0x26, 0x29, 0x2A};
const uint16_t FCFG_STOCK[5][12] = {
    {0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FF3, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF},
    {0x3FB2, 0x3FFB, 0x3FFF, 0x3FFF, 0x3F68, 0x3FC9, 0x3F6A, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF},
    {0x3FC5, 0x3FFD, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF},
    {0x0F4B, 0x011E, 0x280A, 0x3F1E, 0x360A, 0x0515, 0x0000, 0x0000, 0x1930, 0x3FFF, 0x3F31, 0x360A},
    {0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF}};

bool fcfgIntact(bool print) {
  uint16_t w[12];
  bool ok = true;
  if (!enterChecked()) return false;
  for (int b = 0; b < 5; b++) {
    readBlock(FCFG_MODES[b], w, 12);
    const bool same = memcmp(w, FCFG_STOCK[b], sizeof w) == 0;
    if (!same) ok = false;
    if (print || !same) { char t[16]; snprintf(t, sizeof t, "FCFG%02X%s", FCFG_MODES[b], same ? "" : "!!"); printWords(t, w, 12); }
  }
  powerOff();
  return ok;
}

uint8_t readStatus() { opWrite(OP_MODE, 0x13); return opRead(OP_READ_HI); }

// Full-memory test: erase PROM, write all 2048 words with a pseudo-random pattern, read back, compare.
uint16_t testWord(int i) { uint16_t w = (uint16_t)((i * 0x2F1u + 0x1A5u) ^ (i << 5)) & 0x3FFF; return w == 0x3FFF ? 0x2AAA : w; }

void fullMemTest() {
  static uint16_t buf[2048];
  for (int i = 0; i < 2048; i++) buf[i] = testWord(i);
  if (!enterChecked()) return;
  eraseArea(0x30, 0x08);
  powerOff();
  if (!enterChecked()) return;
  const uint32_t t0 = millis();
  for (int i = 0; i < 2048; i += 256) { writeAreaAt(0x30, i, buf + i, 256); delay(1); }
  Serial.printf("  wrote 2048 words in %u ms\n", (unsigned)(millis() - t0));
  powerOff();
  if (!enterChecked()) return;
  static uint16_t rd[2048];
  readBlock(MODE_READ_FLASH, rd, 2048);
  powerOff();
  int bad = 0;
  for (int i = 0; i < 2048; i++) if (rd[i] != buf[i]) { if (bad < 8) Serial.printf("  @%03X wrote %04X read %04X\n", i, buf[i], rd[i]); bad++; }
  Serial.printf(bad ? "FULL TEST: %d / 2048 words WRONG\n" : "FULL TEST: all 2048 words OK\n", bad);
}

void statusProbe() {
  if (!enterChecked()) return;
  Serial.printf("status (A<-13, read 0D):");
  for (int i = 0; i < 6; i++) { Serial.printf(" %02X", readStatus()); delay(1); }
  opWrite(OP_MODE, 0x56);
  Serial.printf("  after A<-56: %02X", readStatus());
  Serial.println();
  powerOff();
}

uint32_t chipEraseArmedMs = 0;
void chipEraseAll() {
  if (chipEraseArmedMs == 0 || millis() - chipEraseArmedMs > 10000) { chipEraseArmedMs = 0; Serial.println("not armed (send K first)"); return; }
  chipEraseArmedMs = 0;
  if (!fcfgIntact(false)) { Serial.println("refusing: FCFG differs from stock copy BEFORE erase"); return; }
  Serial.println("FCFG ok before. chip erase (A<-56, bank 0A, A<-3F, exec2, exec6, 50ms, exec7)...");
  // Exactly like FMD-Link: fresh entry, poll status until (st & 0x22) == 0x22, A<-0x56, erase.
  // No reads before it: a read leaves the address counter at 1 (exec 5).
  bool ready = false;
  for (int tries = 0; tries < 4 && !ready; tries++) {
    enterProg(nullptr);
    for (int i = 0; i < 50 && !ready; i++) { if ((readStatus() & 0x22) == 0x22) ready = true; else delay(1); }
    if (!ready) powerOff();
  }
  if (!ready) { Serial.println("  status never ready"); return; }
  opWrite(OP_MODE, 0x56);
  banksel(0x0A);
  opWrite(OP_MODE, 0x3F);
  opExec(OP_ERASE);
  opExec(OP_START);
  delay(50);
  opExec(OP_END);
  delay(2);
  powerOff();
  Serial.println(fcfgIntact(true) ? "FCFG intact after erase" : "!!! FCFG CHANGED after erase");
  dumpWide("--- after chip erase ---");
}

// Restore UCFG from the saved stock values, with word 0 replaced (default: protection bits set to 1).
uint16_t ucfg0New = 0x00D4;
void restoreUcfg() {
  uint16_t u[16];
  if (!enterChecked()) return;
  readBlock(0x21, u, 16);
  for (int i = 0; i < 12; i++) if (u[i] != 0x3FFF) { powerOff(); Serial.println("refusing: UCFG not blank"); printWords("UCFG", u, 16); return; }
  uint16_t w[12];
  memcpy(w, UCFG_STOCK, sizeof w);
  w[0] = ucfg0New;
  writeArea(0x31, w, 12);
  powerOff();
  dumpWide("--- after UCFG restore ---");
}

void testWriteOfficial() {
  static const uint16_t pat[8] = {0x1234, 0x2AAA, 0x1555, 0x0F0F, 0x30F0, 0x0001, 0x2000, 0x3FFE};
  uint16_t f[8];
  if (!enterChecked()) return;
  eraseArea(0x30, 0x08);
  powerOff();
  if (!enterChecked()) return;
  writeArea(0x30, pat, 8);
  powerOff();
  if (!enterChecked()) return;
  readBlock(MODE_READ_FLASH, f, 8);
  powerOff();
  printWords("expected", pat, 8);
  printWords("readback", f, 8);
  Serial.println(memcmp(pat, f, sizeof f) == 0 ? "*** WRITE OK ***" : "WRITE MISMATCH");
}

// Official-sequence sweep: unlock variant x bank register. Erase, write 8-word pattern, verify.
// Only PROM modes are used (0x30 write, erase as fmdErase); never an FCFG write mode.
void officialSweep() {
  static const uint16_t pat[8] = {0x1234, 0x2AAA, 0x1555, 0x0F0F, 0x30F0, 0x0001, 0x2000, 0x3FFE};
  struct { int unlock; uint8_t bank; } combos[] = {{2, 0x1A}, {0, 0x1A}, {2, 0xFA}, {1, 0xFA}};
  uint16_t f[8];
  const uint8_t savedBank = bankReg; const int savedUnlock = wrUnlock;
  wrSelMode = 0x24; wrSelData = 0x00; wrDelayUs = 3000; wrPulses = 1; wrRelatch = false; wrSplit = 0;
  for (auto& c : combos) {
    wrUnlock = c.unlock;
    bankReg = 0x1A;  // erase exactly as verified before
    if (!enterChecked()) break;
    fmdErase(); powerOff();
    bankReg = c.bank;
    if (!enterChecked()) break;
    fmdWriteFrom0(pat, 8);
    powerOff();
    if (!enterChecked()) break;
    readBlock(MODE_READ_FLASH, f, 8);
    powerOff();
    int wrong = 0;
    for (int i = 0; i < 8; i++) if (f[i] != pat[i]) wrong++;
    Serial.printf("  unlock=%d bank=%02X -> %d/8 wrong%s\n", c.unlock, c.bank, wrong, wrong ? "" : "  *** WRITE OK ***");
    printWords("  got", f, 8);
    if (!wrong) return;  // keep the working settings
  }
  bankReg = savedBank; wrUnlock = savedUnlock;
  Serial.println("official sweep done");
}

// Diagnostic: erase, then write a chosen constant to 8 words, read back.
// Tells whether the write pulse can clear bits at all, independent of data routing.
void writeConst(uint16_t val) {
  uint16_t pat[8], f[8];
  for (int i = 0; i < 8; i++) pat[i] = val;
  if (!enterChecked()) return;
  fmdErase(); powerOff();
  if (!enterChecked()) return;
  readBlock(MODE_READ_FLASH, f, 8);
  bool blank = true; for (int i=0;i<8;i++) if (f[i]!=0x3FFF) blank=false;
  Serial.printf("  after erase blank=%s\n", blank?"yes":"NO");
  powerOff();
  if (!enterChecked()) return;
  fmdWriteFrom0(pat, 8);
  powerOff();
  if (!enterChecked()) return;
  readBlock(MODE_READ_FLASH, f, 8);
  powerOff();
  Serial.printf("  wrote %04X ->", val);
  for (int i=0;i<8;i++) Serial.printf(" %04X", f[i]);
  Serial.println();
}

void dumpState(const char* title) {
  uint16_t f[16], u[16], id[8];
  Serial.println(title);
  if (!enterChecked()) return;
  readBlock(MODE_READ_FLASH, f, 16);
  readBlock(0x21, u, 16);
  readBlock(0x29, id, 8);
  powerOff();
  printWords("flash", f, 16);
  printWords("UCFG", u, 16);
  printWords("FCFG29", id, 8);
}

uint32_t eraseArmedMs = 0;

// FCFG-safe erase sweep. NEVER selects an FCFG-write mode (0x32,0x35,0x36,0x39,0x3A,0x3B,0x3C-0x3F):
// those would corrupt the chip's factory calibration. Only PROM-write(0x30) and UCFG-write(0x31)
// erase modes are tried. Reports the first combo that changes flash, then stops.
bool isFcfgWriteMode(uint8_t m) {
  return m == 0x32 || m == 0x35 || m == 0x36 || m == 0x39 || m == 0x3A || m == 0x3B || (m >= 0x3C);
}

void readFlash8(uint16_t* w) { readBlock(MODE_READ_FLASH, w, 8); }

void armSweep() { sweepArmedMs = millis(); Serial.println("!!! SWEEP ARMED: send 'W' within 10 s (destructive, FCFG-safe)"); }

void eraseSweep() {
  if (sweepArmedMs == 0 || millis() - sweepArmedMs > 10000) { sweepArmedMs = 0; Serial.println("not armed (send Z first)"); return; }
  sweepArmedMs = 0;
  const uint8_t selModes[]  = {0x25, 0x24, 0x22, 0x26, 0x29};
  const uint8_t eraseModes[] = {0x30, 0x31};
  const uint8_t selDatas[]  = {0x08, 0x00, 0xFF, 0x3F, 0x07, 0x3E};
  const uint8_t banks[]     = {0x1A, 0xFA};

  uint16_t base[8], after[8];
  if (!enterChecked()) return;
  readFlash8(base);
  powerOff();
  printWords("baseline", base, 8);
  int tried = 0;

  for (uint8_t sm : selModes)
    for (uint8_t em : eraseModes)
      for (uint8_t sd : selDatas)
        for (uint8_t bk : banks)
          for (int unlock = 0; unlock < 2; unlock++) {
            if (isFcfgWriteMode(sm) || isFcfgWriteMode(em)) continue;  // safety
            if (!enterChecked()) { Serial.println("  (entry lost, stopping)"); return; }
            bankReg = bk;
            if (unlock) opWrite(OP_MODE, 0x56);
            opWrite(OP_MODE, 0x20);
            bankSelect(sm, sd);
            opExec(OP_ADDR_RESET);
            opWrite(OP_MODE, em);
            opExec(OP_ERASE);
            delay(60);
            opExec(OP_END);
            readFlash8(after);
            powerOff();
            tried++;
            if (memcmp(base, after, sizeof base) != 0) {
              Serial.printf("\n*** CHANGE after %d tries: selMode=%02X eraseMode=%02X selData=%02X bank=%02X unlock56=%d\n",
                            tried, sm, em, sd, bk, unlock);
              printWords("after", after, 8);
              return;
            }
            Serial.print('.');
            if (tried % 40 == 0) Serial.println();
          }
  Serial.printf("\nsweep done, %d combos, no change (flash untouched, chip intact)\n", tried);
}

// Read some SFRs with known reset values, for both bank-register candidates.
void sfrProbe() {
  const uint8_t regs[] = {0x03, 0x81, 0x85, 0x8E, 0x8F, 0x0A};
  const char* names[] = {"STATUS(00011xxx)", "OPTION(FF)", "TRISA(FF)", "PCON(0000_0xqq)", "OSCCON", "PCLATH(00)"};
  const uint8_t saved = bankReg;
  for (uint8_t br : {uint8_t(0x1A), uint8_t(0xFA)}) {
    bankReg = br;
    if (!enterChecked()) return;
    bankSelect(0x24, 0x00);
    Serial.printf("bank reg 0x%02X:", br);
    for (int i = 0; i < 6; i++) Serial.printf("  %s=%02X", names[i], sfrRead(regs[i]));
    Serial.println();
    powerOff();
  }
  bankReg = saved;
}


void armErase() {
  eraseArmedMs = millis();
  Serial.println("!!! ERASE ARMED: send 'Y' within 10 s to erase the target chip (stock firmware is lost forever)");
}

void doErase() {
  if (eraseArmedMs == 0 || millis() - eraseArmedMs > 10000) {
    eraseArmedMs = 0;
    Serial.println("erase not armed (send X first)");
    return;
  }
  eraseArmedMs = 0;
  dumpState("--- before erase ---");
  if (!enterChecked()) return;
  Serial.println("erasing...");
  fmdErase();
  powerOff();
  dumpState("--- after erase ---");
}

void testWrite() {
  static const uint16_t pat[8] = {0x1234, 0x2AAA, 0x1555, 0x0F0F, 0x30F0, 0x0001, 0x2000, 0x3FFE};
  uint16_t f[8];
  if (!enterChecked()) return;
  readBlock(MODE_READ_FLASH, f, 8);
  for (int i = 0; i < 8; i++)
    if (f[i] != 0x3FFF) {
      powerOff();
      Serial.println("refusing: words 0..7 are not blank (erase first)");
      printWords("flash", f, 8);
      return;
    }
  Serial.println("writing test pattern to 0x000..0x007...");
  fmdWriteFrom0(pat, 8);
  powerOff();
  if (!enterChecked()) return;
  readBlock(MODE_READ_FLASH, f, 8);
  powerOff();
  printWords("expected", pat, 8);
  printWords("readback", f, 8);
  Serial.println(memcmp(pat, f, sizeof f) == 0 ? "WRITE OK" : "WRITE MISMATCH");
}

// ---------- program a full PROM image sent by the PC (tools/fmdflash.py) ----------
// Protocol: PC sends 'P'; ESP prints "READY"; PC sends 2048 words little-endian (4096 bytes) + 16-bit sum LE.
// ESP erases the PROM array (UCFG is kept), writes non-blank words, verifies, prints PROGRAM OK / FAIL.
// Erase the PROM array (UCFG kept), write all non-blank words, verify. Returns true on success.
bool programWords(const uint16_t* img) {
  static uint16_t rd[2048];
  if (!enterChecked()) { Serial.println("PROGRAM FAIL: no entry"); return false; }
  eraseArea(0x30, 0x08);
  powerOff();
  if (!enterChecked()) { Serial.println("PROGRAM FAIL: no entry"); return false; }
  writeArea(0x30, img, 2048);
  powerOff();
  if (!enterChecked()) { Serial.println("PROGRAM FAIL: no entry"); return false; }
  readBlock(MODE_READ_FLASH, rd, 2048);
  powerOff();
  int bad = 0;
  for (int i = 0; i < 2048; i++) if (rd[i] != (img[i] & 0x3FFF)) { if (bad < 5) Serial.printf("  @%03X want %04X got %04X\n", i, img[i], rd[i]); bad++; }
  if (bad) { Serial.printf("PROGRAM FAIL: %d words differ\n", bad); return false; }
  Serial.println("PROGRAM OK");
  return true;
}

void programImage() {
  static uint16_t img[2048];
  Serial.println("READY");
  Serial.setTimeout(10000);
  uint8_t* p = (uint8_t*)img;
  if (Serial.readBytes(p, 4096) != 4096) { Serial.println("PROGRAM FAIL: timeout receiving image"); return; }
  uint8_t s2[2];
  if (Serial.readBytes(s2, 2) != 2) { Serial.println("PROGRAM FAIL: no checksum"); return; }
  uint16_t sum = 0;
  for (int i = 0; i < 4096; i++) sum += p[i];
  if (sum != (uint16_t)(s2[0] | s2[1] << 8)) { Serial.println("PROGRAM FAIL: checksum mismatch"); return; }
  int used = 0;
  for (int i = 0; i < 2048; i++) { img[i] &= 0x3FFF; if (img[i] != 0x3FFF) used++; }
  Serial.printf("image ok, %d non-blank words\n", used);
  programWords(img);
}

// ---------- run the target and decode its bit-banged UART (auto-baud) ----------
// The chip runs its own firmware (no entry key). ISPCLK/ISPDAT are released; edges on one of them are
// timestamped in an ISR; the bit time is the shortest pulse (firmware sends 'U' = 0x55 for sync).
#if CONFIG_IDF_TARGET_ESP32S3
constexpr int EDGE_N = 8192;
constexpr int VT_N = 12000;
#else
constexpr int EDGE_N = 2048;   // classic ESP32: much less static DRAM; these buffers are diagnostics only
constexpr int VT_N = 3000;
#endif
volatile uint32_t edgeBuf[EDGE_N];   // (t_us << 1) | level
volatile uint32_t edgeHead = 0;
uint32_t edgeT0 = 0;
gpio_num_t edgePin = PIN_DAT;

void IRAM_ATTR edgeIsr(void*) {
  const uint32_t t = (uint32_t)esp_timer_get_time() - edgeT0;
  edgeBuf[edgeHead & (EDGE_N - 1)] = (t << 1) | (uint32_t)gpio_get_level(edgePin);
  edgeHead++;
}

int runPulls = 10;  // CLK DRIVEN LOW + DAT pull-up = normal full-speed run (CLK high = debug step mode)
uint32_t runMs = 1500;  // DAT (PA1) MUST be low at power-up, otherwise the chip does not start user code
void runListen(gpio_num_t pin, uint32_t seconds) {
  powerOff();
  delay(offMs);
  // runPulls: bit0 = CLK pull-up (else pull-down), bit1 = DAT pull-up (else pull-down)
  gpio_set_direction(PIN_CLK, GPIO_MODE_INPUT);
  if (runPulls & 1) { gpio_pulldown_dis(PIN_CLK); gpio_pullup_en(PIN_CLK); } else { gpio_pullup_dis(PIN_CLK); gpio_pulldown_en(PIN_CLK); }
  gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT);
  if (runPulls & 2) { gpio_pulldown_dis(PIN_DAT); gpio_pullup_en(PIN_DAT); } else { gpio_pullup_dis(PIN_DAT); gpio_pulldown_en(PIN_DAT); }
  Serial.printf("[pulls: CLK %s, DAT %s]\n", (runPulls & 1) ? "up" : "down", (runPulls & 2) ? "up" : "down");
  edgePin = pin; edgeHead = 0; edgeT0 = (uint32_t)esp_timer_get_time();
  static bool isrInstalled = false;
  if (!isrInstalled) { gpio_install_isr_service(0); isrInstalled = true; }
  gpio_set_intr_type(pin, GPIO_INTR_ANYEDGE);
  gpio_isr_handler_add(pin, edgeIsr, nullptr);
  gpio_intr_enable(pin);
  vddDrive(1);
  Serial.printf("target running, listening on GPIO%d for %u s (any key stops)\n", (int)pin, (unsigned)seconds);
  uint32_t tail = 0, bitT = 0;
  const uint32_t endMs = millis() + seconds * 1000;
  auto E = [&](uint32_t i) { return edgeBuf[i & (EDGE_N - 1)]; };
  while ((int32_t)(millis() - endMs) < 0 && !Serial.available()) {
    const uint32_t head = edgeHead;
    if (head - tail > EDGE_N - 64) { tail = head - 64; Serial.print("[overflow]"); }
    if (!bitT) {  // auto-baud: shortest pulse among the first 48 edges
      if (head - tail < 48) {
        static uint32_t lastDiag = 0;
        if (millis() - lastDiag > 2000) {
          lastDiag = millis();
          Serial.printf("[edges %u, PA0(L1)=%d PA1(L2)=%d]\n", (unsigned)head, gpio_get_level(PIN_CLK), gpio_get_level(PIN_DAT));
        }
        delay(2); continue;
      }
      uint32_t mn = 0xFFFFFFFF;
      for (uint32_t i = tail + 1; i < tail + 48; i++) {
        const uint32_t d = (E(i) >> 1) - (E(i - 1) >> 1);
        if (d > 8 && d < mn) mn = d;
      }
      bitT = mn;
      Serial.printf("[bit time %u us = %u baud]\n", (unsigned)bitT, (unsigned)(1000000 / bitT));
      continue;
    }
    // find a falling edge (start bit)
    while (tail != head && (E(tail) & 1)) tail++;
    if (tail == head) { delay(1); continue; }
    const uint32_t t0 = E(tail) >> 1;
    const uint32_t now = (uint32_t)esp_timer_get_time() - edgeT0;
    if (now < t0 + 10 * bitT + 50) { delay(1); continue; }  // frame not complete yet
    uint8_t c = 0;
    uint32_t j = tail;
    for (int b = 0; b < 8; b++) {
      const uint32_t ts = t0 + bitT + bitT / 2 + b * bitT;
      while (j + 1 != edgeHead && (E(j + 1) >> 1) <= ts) j++;
      if (E(j) & 1) c |= 1 << b;
    }
    const uint32_t tend = t0 + 9 * bitT + bitT / 2;
    while (tail != edgeHead && (E(tail) >> 1) <= tend) tail++;
    if (c != 'U') Serial.write(c);
  }
  while (Serial.available()) Serial.read();
  gpio_intr_disable(pin);
  gpio_isr_handler_remove(pin);
  gpio_pullup_dis(PIN_CLK); gpio_pulldown_dis(PIN_CLK); gpio_pulldown_dis(PIN_DAT);
  gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT);
  datDrive();
  powerOff();
  Serial.println("\n[target off]");
}

// ---------- run target, receive self-clocked serial (PA0 = clock, PA1 = data) ----------
// Byte start: DAT falls while CLK high. Then 8 bits MSB first, sampled on CLK rising edges.
volatile uint32_t syncBuf[EDGE_N];   // bit1 = event type (0 = CLK rise, 1 = DAT fall), bit0 = level of the other pin
volatile uint32_t syncHead = 0;
void IRAM_ATTR clkRiseIsr(void*) { syncBuf[syncHead & (EDGE_N - 1)] = (0u << 1) | (uint32_t)gpio_get_level(PIN_DAT); syncHead++; }
void IRAM_ATTR datFallIsr(void*) { syncBuf[syncHead & (EDGE_N - 1)] = (1u << 1) | (uint32_t)gpio_get_level(PIN_CLK); syncHead++; }

void runSync(uint32_t seconds) {
  powerOff(); delay(offMs);
  gpio_set_direction(PIN_CLK, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_CLK); gpio_pulldown_en(PIN_CLK);
  gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_DAT); gpio_pulldown_en(PIN_DAT);
  static bool inst = false;
  if (!inst) { gpio_install_isr_service(0); inst = true; }
  syncHead = 0;
  gpio_set_intr_type(PIN_CLK, GPIO_INTR_POSEDGE); gpio_isr_handler_add(PIN_CLK, clkRiseIsr, nullptr); gpio_intr_enable(PIN_CLK);
  gpio_set_intr_type(PIN_DAT, GPIO_INTR_NEGEDGE); gpio_isr_handler_add(PIN_DAT, datFallIsr, nullptr); gpio_intr_enable(PIN_DAT);
  vddDrive(1);
  Serial.printf("target running (sync rx, CLK/DAT pulled down) for %u s, any key stops\n", (unsigned)seconds);
  uint32_t tail = 0; int bits = -1; uint8_t cur = 0; uint32_t bytes = 0, events = 0;
  const uint32_t endMs = millis() + seconds * 1000;
  while ((int32_t)(millis() - endMs) < 0 && !Serial.available()) {
    const uint32_t head = syncHead;
    if (head - tail > EDGE_N - 16) { tail = head; Serial.print("[ovf]"); }
    if (tail == head) { delay(1); continue; }
    while (tail != head) {
      const uint32_t e = syncBuf[tail & (EDGE_N - 1)]; tail++; events++;
      if (e & 2) { if (e & 1) { bits = 0; cur = 0; } }          // start condition
      else if (bits >= 0) {
        cur = (cur << 1) | (e & 1);
        if (++bits == 8) { Serial.write(cur); bytes++; bits = -1; }
      }
    }
  }
  while (Serial.available()) Serial.read();
  gpio_intr_disable(PIN_CLK); gpio_isr_handler_remove(PIN_CLK);
  gpio_intr_disable(PIN_DAT); gpio_isr_handler_remove(PIN_DAT);
  gpio_pulldown_dis(PIN_CLK); gpio_pulldown_dis(PIN_DAT);
  gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT);
  datDrive(); powerOff();
  Serial.printf("\n[target off; %u events, %u bytes]\n", (unsigned)events, (unsigned)bytes);
}

// Polling sampler (no interrupts): power target with given pulls, sample PA0/PA1 for 1 s.
void pollPins() {
  for (int pulls = 0; pulls < 4; pulls++) {
    powerOff(); delay(offMs);
    gpio_set_direction(PIN_CLK, GPIO_MODE_INPUT); gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT);
    if (pulls & 1) { gpio_pulldown_dis(PIN_CLK); gpio_pullup_en(PIN_CLK); } else { gpio_pullup_dis(PIN_CLK); gpio_pulldown_en(PIN_CLK); }
    if (pulls & 2) { gpio_pulldown_dis(PIN_DAT); gpio_pullup_en(PIN_DAT); } else { gpio_pullup_dis(PIN_DAT); gpio_pulldown_en(PIN_DAT); }
    vddDrive(1);
    const int64_t t0 = esp_timer_get_time();
    int lc = -1, ld = -1; uint32_t tc = 0, td = 0, hc = 0, hd = 0, n = 0;
    int64_t firstC = -1, firstD = -1;
    while (esp_timer_get_time() - t0 < 1000000) {
      const int c = gpio_get_level(PIN_CLK), d = gpio_get_level(PIN_DAT);
      if (lc >= 0 && c != lc) { tc++; if (firstC < 0) firstC = esp_timer_get_time() - t0; }
      if (ld >= 0 && d != ld) { td++; if (firstD < 0) firstD = esp_timer_get_time() - t0; }
      lc = c; ld = d; hc += c; hd += d; n++;
    }
    Serial.printf("pulls CLK %-4s DAT %-4s: PA0 toggles %6u (high %3u%%, first @%lld us)  PA1 toggles %6u (high %3u%%, first @%lld us)\n",
                  (pulls & 1) ? "up" : "down", (pulls & 2) ? "up" : "down", (unsigned)tc, (unsigned)(100 * hc / n), firstC,
                  (unsigned)td, (unsigned)(100 * hd / n), firstD);
  }
  gpio_pullup_dis(PIN_CLK); gpio_pulldown_dis(PIN_CLK); gpio_pullup_dis(PIN_DAT); gpio_pulldown_dis(PIN_DAT);
  gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT); datDrive(); powerOff();
}

// DATA EEPROM dump via ISP (FMD-Link 0x800c3f4): A<-0x23; per byte 9<-addr, exec 1, read op 0x0C.
void eeDump(int n) {
  if (!enterChecked()) return;
  opWrite(OP_MODE, 0x23);
  Serial.print("EEPROM:");
  for (int a = 0; a < n; a++) {
    opWrite(OP_MSB, a);
    opExec(OP_LATCH);
    const uint8_t v = opRead(OP_READ_LO);
    if (a % 16 == 0) Serial.printf("\n  %02X:", a);
    Serial.printf(" %02X", v);
  }
  Serial.println();
  powerOff();
}

// VDD monitor: GPIO7 (if still wired to L5) becomes an ADC input; target powered by GPIO4 (+15,16,17).
void vddMonitor() {
  powerOff(); delay(500);
  gpio_set_direction(PIN_SENSE, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_SENSE); gpio_pulldown_dis(PIN_SENSE);
  Serial.printf("off: SENSE = %d mV\n", analogReadMilliVolts(PIN_SENSE));
  gpio_set_direction(PIN_CLK, GPIO_MODE_INPUT); gpio_pulldown_en(PIN_CLK);
  gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT); gpio_pulldown_en(PIN_DAT);
  gpio_set_level(PIN_VDD, 1);
  for (int i = 0; i < VDD_EXTRA_N; i++) if (VDD_EXTRA[i] != PIN_SENSE) gpio_set_level(VDD_EXTRA[i], 1);
  int mn = 9999, mx = 0; long sum = 0; const int N = 400;
  const uint32_t t0 = millis();
  for (int i = 0; i < N; i++) { int v = analogReadMilliVolts(PIN_SENSE); mn = v < mn ? v : mn; mx = v > mx ? v : mx; sum += v; delay(2); }
  Serial.printf("on (chip running %u ms): SENSE avg %ld mV, min %d, max %d\n", (unsigned)(millis() - t0), sum / N, mn, mx);
  gpio_pulldown_dis(PIN_CLK); gpio_pulldown_dis(PIN_DAT);
  gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT); datDrive();
  powerOff();
  gpio_reset_pin(PIN_SENSE); gpio_set_direction(PIN_SENSE, GPIO_MODE_OUTPUT); gpio_set_drive_capability(PIN_SENSE, GPIO_DRIVE_CAP_3);
  gpio_set_level(PIN_SENSE, 0);
}

// ---- status LED, rendered by its own task on core 0 (ISP bit-banging runs on core 1, unaffected) ----
// S3 RGB: blue = working, green = OK, red x N = error N, magenta = battery mode.
// Classic ESP32 single blue LED: fast blink = working, SOLID = OK, N blinks every 3 s = error N, slow blink = battery mode.
enum : uint8_t { ST_IDLE, ST_WORK, ST_OK, ST_ERR, ST_BATT, ST_OK2 };   // ST_OK = YA-ID002 flashed (green), ST_OK2 = V2.0 (cyan)
volatile uint8_t ledStatus = ST_IDLE, ledErr = 0;
void setStatus(uint8_t st, uint8_t err = 0) { ledErr = err; ledStatus = st; }

void ledTask(void*) {
#ifndef RGB_BUILTIN
  gpio_reset_pin(PIN_STATUS_LED); gpio_set_direction(PIN_STATUS_LED, GPIO_MODE_OUTPUT);
#endif
  uint32_t last = 0xFFFFFFFF;
  for (;;) {
    const uint32_t t = millis();
    bool on = false; uint8_t r = 0, g = 0, b = 0;
    switch (ledStatus) {
      case ST_WORK: b = 40;
#ifdef RGB_BUILTIN
        on = true;
#else
        on = (t / 100) % 2;
#endif
        break;
      case ST_OK: g = 50; on = true; break;
      case ST_OK2: g = 25; b = 60;          // turquoise-blue, clearly not green
        on = true;                       // classic ESP32 (one LED): steady = flashed, for both board types
        break;
      case ST_ERR: { const uint32_t idx = (t % 3000) / 300; on = idx < ledErr * 2u && (idx % 2) == 0; r = 60; } break;
      case ST_BATT: r = 40; b = 40;
#ifdef RGB_BUILTIN
        on = true;
#else
        on = (t % 1000) < 500;
#endif
        break;
      default: break;
    }
    const uint32_t key = on ? (1u << 24 | r << 16 | g << 8 | b) : 0;
    if (key != last) {
      last = key;
#ifdef RGB_BUILTIN
      rgbLedWrite(RGB_BUILTIN, on ? r : 0, on ? g : 0, on ? b : 0);
#else
      gpio_set_level(PIN_STATUS_LED, on);
#endif
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void rebootToDownload() {
#ifdef RTC_CNTL_FORCE_DOWNLOAD_BOOT
  REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
#endif
  esp_restart();   // classic ESP32: plain reboot (esptool resets it into download mode via DTR/RTS)
}

// Is L5 held by a STRONG external supply (lock regulator / batteries)? Load L5 with the ESP's weak pull-downs
// (~45k each) and see whether the voltage holds. A phantom feed (ESP leakage, ~8k source) collapses below 2.0 V.
bool strongSupplyOnL5() {
  int v0 = 0; for (int i = 0; i < 8; i++) v0 += analogReadMilliVolts(PIN_SENSE); v0 /= 8;
  gpio_pulldown_en(PIN_VDD);
  for (int i = 0; i < VDD_EXTRA_N; i++) if (VDD_EXTRA[i] != PIN_SENSE) gpio_pulldown_en(VDD_EXTRA[i]);
  delay(400);
  int mv = 0; for (int i = 0; i < 8; i++) mv += analogReadMilliVolts(PIN_SENSE); mv /= 8;
  gpio_pulldown_dis(PIN_VDD);
  for (int i = 0; i < VDD_EXTRA_N; i++) gpio_pulldown_dis(VDD_EXTRA[i]);
  const bool strong = mv > 2500 && (v0 - mv) < 150;   // a regulator barely moves under ~11k of load
  Serial.printf("[L5: %d mV unloaded, %d mV under weak load -> %s]\n", v0, mv, strong ? "STRONG supply (batteries?)" : "no strong supply");
  return strong;
}

// External (battery) power mode. ALL ESP pins wired to L5 are released (inputs) so the lock's own regulator
// can power the board; ISPCLK is held LOW (normal run mode), ISPDAT pulled up. VDD is monitored on GPIO7 (ADC).
// Exits only when VDD has been ~0 V for 2 s after a key press (batteries removed) -> never shorts the battery rail.
void batteryMode() {
  allLow();
  gpio_set_direction(PIN_VDD, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_VDD); gpio_pulldown_dis(PIN_VDD);
  for (int i = 0; i < VDD_EXTRA_N; i++) { gpio_set_direction(VDD_EXTRA[i], GPIO_MODE_INPUT); gpio_pullup_dis(VDD_EXTRA[i]); gpio_pulldown_dis(VDD_EXTRA[i]); }
  gpio_pullup_dis(PIN_SENSE); gpio_pulldown_dis(PIN_SENSE);
  gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT); gpio_set_level(PIN_CLK, 0);
  gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT); gpio_pulldown_dis(PIN_DAT); gpio_pullup_en(PIN_DAT);
  setStatus(ST_BATT);
  Serial.println("BATTERY MODE: ESP no longer powers L5. Keys: q exit (after batteries out), B reboot-to-flash, r/c CLK release/low, d/f DAT pulldown/float, g/h L5 pulldowns on/off");
  bool wantExit = false; uint32_t lowSince = 0, lastPrint = 0;
  int wmin = 9999, wmax = 0;
  while (true) {
    const int mv = analogReadMilliVolts(PIN_SENSE);
    wmin = mv < wmin ? mv : wmin; wmax = mv > wmax ? mv : wmax;
    if (Serial.available()) {
      const int c = Serial.read();
      if (c == 'B') {             // reboot into download mode (safe: setup() releases L5 before anything else)
        Serial.println("rebooting into download mode"); Serial.flush();
        rebootToDownload();
      } else if (c == 'r') {      // diagnostics: CLK released (input, no pulls)
        gpio_set_direction(PIN_CLK, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_CLK); gpio_pulldown_dis(PIN_CLK);
        Serial.println("[CLK released]");
      } else if (c == 'c') {      // CLK driven low again
        gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT); gpio_set_level(PIN_CLK, 0); Serial.println("[CLK low]");
      } else if (c == 'd') {      // DAT: pull-down
        gpio_pullup_dis(PIN_DAT); gpio_pulldown_en(PIN_DAT); Serial.println("[DAT pull-down]");
      } else if (c == 'f') {      // DAT: floating
        gpio_pullup_dis(PIN_DAT); gpio_pulldown_dis(PIN_DAT); Serial.println("[DAT floating]");
      } else if (c == 'g') {      // L5 pins: weak pull-DOWN (45k each) to see if the 2.4 V source is weak
        gpio_pulldown_en(PIN_VDD); for (int i = 0; i < VDD_EXTRA_N; i++) if (VDD_EXTRA[i] != PIN_SENSE) gpio_pulldown_en(VDD_EXTRA[i]);
        Serial.println("[L5 weak pull-downs ON]");
      } else if (c == 'h') {
        gpio_pulldown_dis(PIN_VDD); for (int i = 0; i < VDD_EXTRA_N; i++) gpio_pulldown_dis(VDD_EXTRA[i]);
        Serial.println("[L5 weak pull-downs OFF]");
      } else if (c == 'q') {
        wantExit = true;
        gpio_pullup_dis(PIN_DAT);   // the DAT pull-up alone back-powers an unpowered board
        Serial.println("[exit requested: waiting for VDD = 0 (remove batteries)]");
      }
    }
    if (millis() - lastPrint > 1000) { lastPrint = millis(); Serial.printf("[VDD %d mV, min %d max %d]\n", mv, wmin, wmax); wmin = 9999; wmax = 0; }
    if (mv < 300) { if (!lowSince) lowSince = millis(); } else lowSince = 0;
    if (wantExit && lowSince && millis() - lowSince > 2000) break;
    if (wantExit && millis() - lastPrint > 900 && millis() - lastPrint < 960) {
      if (!strongSupplyOnL5()) break;
      Serial.println("[still powered externally: remove the batteries]");
    }
    delayMicroseconds(500);
  }
  for (int i = 0; i < VDD_EXTRA_N; i++) { gpio_reset_pin(VDD_EXTRA[i]); gpio_set_direction(VDD_EXTRA[i], GPIO_MODE_OUTPUT); gpio_set_drive_capability(VDD_EXTRA[i], GPIO_DRIVE_CAP_3); }
  gpio_set_direction(PIN_VDD, GPIO_MODE_INPUT_OUTPUT);
  gpio_pullup_dis(PIN_DAT); datDrive();
  powerOff();
  setStatus(ST_IDLE);
  Serial.println("BATTERY MODE off: ESP powers L5 again (VDD off now).");
}

// Current-signature timing: run the target (pins per runPulls) powered by GPIO4/15/16/17 while GPIO7 samples L5.
// The firmware switches a big load on/off; we report the durations of the low-VDD (load on) and high phases.
void vddTiming(uint32_t ms) {
  powerOff(); delay(offMs);
  gpio_set_direction(PIN_SENSE, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_SENSE); gpio_pulldown_dis(PIN_SENSE);
  gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT); gpio_set_level(PIN_CLK, 0);
  gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT); gpio_pullup_en(PIN_DAT);
  gpio_set_drive_capability(PIN_VDD, GPIO_DRIVE_CAP_3);   // single-pin supply: VDD below ADC ceiling, bigger dips
  gpio_set_level(PIN_VDD, 1);
  static uint16_t sv[VT_N]; static uint32_t st[VT_N];
  int n = 0; const uint32_t t0 = millis();
  while (millis() - t0 < ms && n < VT_N) { sv[n] = analogReadMilliVolts(PIN_SENSE); st[n] = micros(); n++; }
  powerOff();
  gpio_set_drive_capability(PIN_VDD, GPIO_DRIVE_CAP_3);
  gpio_set_direction(PIN_SENSE, GPIO_MODE_OUTPUT);
  gpio_pulldown_dis(PIN_DAT); gpio_pullup_dis(PIN_DAT); datDrive();
  int mn = 9999, mx = 0;
  for (int i = n / 10; i < n; i++) { mn = sv[i] < mn ? sv[i] : mn; mx = sv[i] > mx ? sv[i] : mx; }
  const int th = (mn + mx) / 2;
  Serial.printf("samples %d over %u ms, VDD min %d max %d mV, threshold %d\n", n, (unsigned)ms, mn, mx, th);
  int state = -1; uint32_t tEdge = 0; int shown = 0;
  for (int i = 0; i < n && shown < 24; i++) {
    const int s = sv[i] < th ? 1 : 0;   // 1 = load on
    if (state < 0) { state = s; tEdge = st[i]; continue; }
    if (s != state) {
      Serial.printf("%s %u ms | ", state ? "ON" : "off", (unsigned)((st[i] - tEdge) / 1000));
      state = s; tEdge = st[i]; shown++;
    }
  }
  Serial.println();
}

// Raw edge dump: run target for `ms`, then print intervals (us) between edges on PA1, with levels.
void rawEdges(uint32_t ms) {
  powerOff(); delay(offMs);
  gpio_set_direction(PIN_CLK, GPIO_MODE_INPUT);
  if (runPulls & 1) { gpio_pulldown_dis(PIN_CLK); gpio_pullup_en(PIN_CLK); } else { gpio_pullup_dis(PIN_CLK); gpio_pulldown_en(PIN_CLK); }
  gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT);
  if (runPulls & 2) { gpio_pulldown_dis(PIN_DAT); gpio_pullup_en(PIN_DAT); } else { gpio_pullup_dis(PIN_DAT); gpio_pulldown_en(PIN_DAT); }
  if (runPulls & 4) { gpio_pullup_dis(PIN_CLK); gpio_pulldown_dis(PIN_CLK); gpio_pullup_dis(PIN_DAT); gpio_pulldown_dis(PIN_DAT); }
  if (runPulls & 8) { gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT); gpio_set_level(PIN_CLK, 0); }   // drive CLK low
  Serial.printf("[run pulls=%d]\n", runPulls);
  edgePin = PIN_DAT;
  if (runPulls & 16) {   // 200 kHz square wave on ISPCLK during the run (debug-step test)
    ledcAttach(5, 200000, 4);
    ledcWrite(5, 8);
  } edgeHead = 0; edgeT0 = (uint32_t)esp_timer_get_time();
  static bool inst = false;
  if (!inst) { gpio_install_isr_service(0); inst = true; }
  gpio_set_intr_type(PIN_DAT, GPIO_INTR_ANYEDGE);
  gpio_isr_handler_add(PIN_DAT, edgeIsr, nullptr);
  gpio_intr_enable(PIN_DAT);
  vddDrive(1);
  delay(ms);
  gpio_intr_disable(PIN_DAT); gpio_isr_handler_remove(PIN_DAT);
  if (runPulls & 16) { ledcDetach(5); gpio_reset_pin(PIN_CLK); gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT); gpio_set_drive_capability(PIN_CLK, GPIO_DRIVE_CAP_1); }
  const uint32_t n = edgeHead < EDGE_N ? edgeHead : EDGE_N;
  Serial.printf("edges: %u; showing gaps > 20 us as  @abs_ms:gap_us  (k = skipped short edges)\n", (unsigned)edgeHead);
  uint32_t skipped = 0, shown = 0;
  for (uint32_t i = 1; i < n && shown < 300; i++) {
    const uint32_t t = edgeBuf[i] >> 1, prev = edgeBuf[i - 1] >> 1;
    if (t - prev <= 20) { skipped++; continue; }
    if (skipped) { Serial.printf("[%uk] ", (unsigned)skipped); skipped = 0; }
    Serial.printf("@%u:%u%c ", (unsigned)(prev / 1000), (unsigned)(t - prev), (edgeBuf[i - 1] & 1) ? 'H' : 'L');
    if (++shown % 10 == 0) Serial.println();
  }
  if (skipped) Serial.printf("[%uk]", (unsigned)skipped);
  Serial.println();
  gpio_pullup_dis(PIN_CLK); gpio_pulldown_dis(PIN_CLK); gpio_pulldown_dis(PIN_DAT);
  gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT);
  datDrive(); powerOff();
}

// '^' frequency probe: power the target from the ESP (3.3 V, so its pins stay 3.3 V-safe), run it (CLK low),
// and measure the signal on PIN_PROBE (board V2.0: wire PIN_PROBE to pad C1 = MCU leg 5 = PC3, front panel OFF).
void freqProbe() {
  powerOff(); delay(offMs);
  gpio_reset_pin(PIN_PROBE);
  gpio_set_direction(PIN_PROBE, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_PROBE); gpio_pulldown_dis(PIN_PROBE);
  gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_DAT); gpio_pulldown_en(PIN_DAT);
  gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT); gpio_set_level(PIN_CLK, 0);
  vddDrive(1);
  const uint32_t tStart = millis();
  delay(300);
  const uint32_t mask = 1u << (PIN_PROBE & 31);
  for (int r = 0; r < 40; r++) {
    uint32_t trans = 0, high = 0, n = 0;
    portDISABLE_INTERRUPTS();
    const int64_t t0 = esp_timer_get_time();
    uint32_t prev = REG_READ(GPIO_IN_REG) & mask;
    while (esp_timer_get_time() - t0 < 20000) {
      const uint32_t v = REG_READ(GPIO_IN_REG) & mask;
      if (v != prev) { trans++; prev = v; }
      if (v) high++;
      n++;
    }
    portENABLE_INTERRUPTS();
    Serial.printf("PROBE t=%4u ms: %u transitions in 20 ms -> %.1f kHz, high %u%%, %u samples\n",
                  (unsigned)(millis() - tStart), (unsigned)trans, trans / 2.0 / 20.0, (unsigned)(100ull * high / (n ? n : 1)), (unsigned)n);
    delay(230);
  }
  datDrive(); powerOff();
}

// Passive line sniffer on ISPDAT's ESP pin (board V2.0: move the L2 wire to the front-panel pad C1 = MCU leg 5).
// The ESP drives NOTHING (L5/CLK released): the lock runs on its own batteries. Records every edge for `seconds`
// (or until a key), then prints "level:duration_us" pairs for offline decoding.
void sniffLine(uint32_t seconds, bool pullUp) {
  gpio_set_direction(PIN_VDD, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_VDD); gpio_pulldown_dis(PIN_VDD);
  for (int i = 0; i < VDD_EXTRA_N; i++) { gpio_set_direction(VDD_EXTRA[i], GPIO_MODE_INPUT); gpio_pullup_dis(VDD_EXTRA[i]); gpio_pulldown_dis(VDD_EXTRA[i]); }
  gpio_set_direction(PIN_CLK, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_CLK); gpio_pulldown_dis(PIN_CLK);
  gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT); gpio_pulldown_dis(PIN_DAT);
  if (pullUp) gpio_pullup_en(PIN_DAT); else gpio_pullup_dis(PIN_DAT);
  static bool inst = false;
  if (!inst) { gpio_install_isr_service(0); inst = true; }
  edgePin = PIN_DAT; edgeHead = 0; edgeT0 = (uint32_t)esp_timer_get_time();
  const int lvl0 = gpio_get_level(PIN_DAT);
  gpio_set_intr_type(PIN_DAT, GPIO_INTR_ANYEDGE);
  gpio_isr_handler_add(PIN_DAT, edgeIsr, nullptr);
  gpio_intr_enable(PIN_DAT);
  Serial.printf("SNIFF START (%u s, pull-up %s), line now %s. Present the bracelet now. Any key stops.\n",
                (unsigned)seconds, pullUp ? "on" : "off", lvl0 ? "HIGH" : "LOW");
  const uint32_t t0 = millis();
  uint32_t lastN = 0, lastRep = 0;
  while (millis() - t0 < seconds * 1000 && edgeHead < EDGE_N) {
    if (Serial.available()) { Serial.read(); break; }
    if (millis() - lastRep > 2000) { lastRep = millis(); if (edgeHead != lastN) { Serial.printf("[edges %u]\n", (unsigned)edgeHead); lastN = edgeHead; } }
    delay(5);
  }
  gpio_intr_disable(PIN_DAT); gpio_isr_handler_remove(PIN_DAT);
  const uint32_t n = edgeHead < EDGE_N ? edgeHead : EDGE_N;
  Serial.printf("SNIFF DATA start=%c edges=%u\n", lvl0 ? 'H' : 'L', (unsigned)n);
  // each entry: level AFTER the edge, time since start; print level-before:duration pairs
  uint32_t prevT = 0; int prevL = lvl0;
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t t = edgeBuf[i] >> 1;
    Serial.printf("%c%u ", prevL ? 'H' : 'L', (unsigned)(t - prevT));
    prevT = t; prevL = edgeBuf[i] & 1;
    if (i % 16 == 15) Serial.println();
  }
  Serial.println("\nSNIFF END");
  gpio_pullup_dis(PIN_DAT);
  // pins stay released (inputs): reset the ESP (RST) before flashing a lock again
}

// ====================== STANDALONE AUTO-FLASH (press RST or BOOT) ======================
// Detects the board type (probe image), then flashes the matching embedded image (lock_image.h), end to end.
// Status LED (see ledTask): working / OK / error N blinks:
//   1 = no chip / no programming mode (wires? batteries?), 2 = UCFG (unprotect) failed, 3 = program/verify failed,
//   4 = BATTERIES IN THE LOCK (nothing done, L5 left released), 5 = board type not recognised.
// OK: RGB green = YA-ID002 flashed, turquoise-blue = V2.0 flashed (classic ESP32: LED steady for both).
// On success the lock firmware is run for 4.5 s: on its first boot the LOCK's LED flashes 5 times = it really runs.
Preferences prefs;
bool autoOnBoot = false;
int afResult = -1;           // -1 = none yet

void releaseL5() {           // idle state: never drive the lock's supply rail when nothing is being done
  gpio_set_direction(PIN_VDD, GPIO_MODE_INPUT); gpio_pullup_dis(PIN_VDD); gpio_pulldown_dis(PIN_VDD);
  for (int i = 0; i < VDD_EXTRA_N; i++) { gpio_set_direction(VDD_EXTRA[i], GPIO_MODE_INPUT); gpio_pullup_dis(VDD_EXTRA[i]); gpio_pulldown_dis(VDD_EXTRA[i]); }
}

void driveL5Again() {
  // An ADC read routes the SENSE pad to the RTC/analog mux: its digital output is then disconnected and the lock
  // would be powered by the remaining pin(s) only (marginal for flash writes). Route every L5 pad back to digital.
  for (int i = 0; i < VDD_EXTRA_N; i++) if (rtc_gpio_is_valid_gpio(VDD_EXTRA[i])) rtc_gpio_deinit(VDD_EXTRA[i]);
  if (rtc_gpio_is_valid_gpio(PIN_VDD)) rtc_gpio_deinit(PIN_VDD);
  for (int i = 0; i < VDD_EXTRA_N; i++) { gpio_set_direction(VDD_EXTRA[i], GPIO_MODE_OUTPUT); gpio_set_drive_capability(VDD_EXTRA[i], GPIO_DRIVE_CAP_3); }
  gpio_set_direction(PIN_VDD, GPIO_MODE_INPUT_OUTPUT);
  gpio_set_drive_capability(PIN_VDD, GPIO_DRIVE_CAP_3);
}

bool batteriesInLock() {
  releaseL5();
  allLow();
  delay(300);
  int mv = 0; for (int i = 0; i < 8; i++) mv += analogReadMilliVolts(PIN_SENSE); mv /= 8;
  if (mv < 1000) return false;
  return strongSupplyOnL5();
}

void runLockBriefly(uint32_t ms) {   // normal run mode: ISPCLK held low, ISPDAT pulled up
  powerOff(); delay(offMs);
  gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT); gpio_set_level(PIN_CLK, 0);
  gpio_set_direction(PIN_DAT, GPIO_MODE_INPUT); gpio_pulldown_dis(PIN_DAT); gpio_pullup_en(PIN_DAT);
  vddDrive(1);
  delay(ms);
  gpio_pullup_dis(PIN_DAT); datDrive();
  powerOff();
}

// ---- board type: flash + run the probe (firmware/lock-mcu/boardid.c), read its answer from the data EEPROM ----
// Probe EEPROM: E0 = A1 (YA-ID002, Ci522 answered) / B2 (V2.0, bias levels on PA2+PA3+PC0) / EE (unknown),
// E1..E3 = PA3 / PC0 / PA2 levels (0..255 of VDD), E4 = Ci522 VersionReg, E5 = run counter (+1 per run).
enum { BOARD_UNKNOWN = 0, BOARD_YA = 1, BOARD_V2 = 2 };
const char* boardName(int b) { return b == BOARD_YA ? "YA-ID002 (Ci522, Mifare 13.56 MHz)" : b == BOARD_V2 ? "V2.0 (125 kHz EM4100)" : "UNKNOWN"; }

bool eeRead(uint8_t start, uint8_t* out, int n) {
  if (!enterChecked()) return false;
  opWrite(OP_MODE, 0x23);
  for (int i = 0; i < n; i++) { opWrite(OP_MSB, start + i); opExec(OP_LATCH); out[i] = opRead(OP_READ_LO); }
  powerOff();
  return true;
}

int detectBoard() {
  uint8_t before[6], e[6];
  Serial.printf("detecting the board type (probe %s)...\n", IMG_PROBE_NAME);
  if (!eeRead(0xE0, before, 6)) return BOARD_UNKNOWN;
  if (!programWords(IMG_PROBE) && !programWords(IMG_PROBE)) return BOARD_UNKNOWN;
  runLockBriefly(1500);
  if (!eeRead(0xE0, e, 6)) return BOARD_UNKNOWN;
  Serial.printf("probe: result %02X, PA3 %u%% PC0 %u%% PA2 %u%% of VDD, Ci522 VersionReg %02X, runs %u -> %u\n",
                e[0], e[1] * 100 / 255, e[2] * 100 / 255, e[3] * 100 / 255, e[4], before[5], e[5]);
  if (e[5] == before[5]) { Serial.println("probe did not run (counter unchanged)"); return BOARD_UNKNOWN; }
  if (e[0] == 0xA1) return BOARD_YA;
  if (e[0] == 0xB2) return BOARD_V2;
  return BOARD_UNKNOWN;
}

int lastBoard = BOARD_UNKNOWN;

int autoFlash() {
  Serial.printf("\n=== AUTO FLASH (board auto-detect): YA-ID002 -> %s, V2.0 -> %s ===\n", IMG_YA_NAME, IMG_V2_NAME);
  setStatus(ST_WORK);
  lastBoard = BOARD_UNKNOWN;
  if (batteriesInLock()) { Serial.println("ERROR 4: batteries in the lock. Remove them, then press RST."); return 4; }
  driveL5Again();
  powerOff();
  uint16_t u[16], v[16];
  if (!enterChecked()) { powerOff(); Serial.println("ERROR 1: no programming mode (wires L1 L2 L4 L5? batteries out?)"); return 1; }
  readBlock(0x21, u, 16);
  bool blank = true; for (int i = 0; i < 12; i++) if (u[i] != 0x3FFF) blank = false;
  if (blank) { powerOff(); Serial.println("ERROR 1: UCFG blank (no chip?)"); return 1; }
  printWords("UCFG", u, 12);
  if (memcmp(u, UCFG_TARGET, sizeof UCFG_TARGET) != 0) {
    Serial.println("stock config -> erase + unprotect");
    uint16_t w[12];
    memcpy(w, u, sizeof w);
    memcpy(w, UCFG_TARGET, sizeof UCFG_TARGET);
    eraseArea(0x31, 0x08);              // erases UCFG + PROM (removes read protection)
    writeArea(0x31, w, 12);             // same session: never power-cycle with a blank UCFG
    powerOff();
    if (!enterChecked()) { powerOff(); Serial.println("ERROR 2: no entry after unprotect"); return 2; }
    readBlock(0x21, v, 16);
    powerOff();
    printWords("UCFG new", v, 12);
    if (memcmp(v, w, sizeof w) != 0) { Serial.println("ERROR 2: UCFG read-back mismatch"); return 2; }
  } else {
    powerOff();
    Serial.println("already our config (re-flash / update)");
  }
  const int board = detectBoard();
  Serial.printf("BOARD: %s\n", boardName(board));
  if (board == BOARD_UNKNOWN) {
    Serial.println("ERROR 5: board type not recognised (front panel unplugged? wires?). Lock left with the probe only.");
    return 5;
  }
  const uint16_t* img = board == BOARD_YA ? IMG_YA : IMG_V2;
  Serial.printf("flashing %s (sum %04X)\n", board == BOARD_YA ? IMG_YA_NAME : IMG_V2_NAME, board == BOARD_YA ? IMG_YA_SUM : IMG_V2_SUM);
  if (!programWords(img)) {
    Serial.println("verify failed -> erase + program again");
    if (!programWords(img)) { Serial.println("ERROR 3: program/verify failed twice"); return 3; }
  }
  lastBoard = board;
  Serial.println("running the lock firmware for 4.5 s (first boot: the lock plays a tune)");
  runLockBriefly(4500);
  Serial.printf("=== AUTO FLASH OK: %s ===\n", boardName(board));
  return 0;
}

void doAutoFlash() {
  afResult = autoFlash();
  if (afResult != 4) { powerOff(); releaseL5(); }
  setStatus(afResult == 0 ? (lastBoard == BOARD_V2 ? ST_OK2 : ST_OK) : ST_ERR, afResult);
}


void help() {
  Serial.println(
      "commands you need:\n"
      "  D  read the chip: first PROM words, UCFG, FCFG29 (read only, safe)\n"
      "  i  full identify dump: PROM start, UCFG, all FCFG blocks (read only)\n"
      "  y  dump the data EEPROM (256 bytes)\n"
      "  P  program a PROM image sent by the PC (use tools/fmdflash.py)\n"
      "  F then H  UNPROTECT: erase UCFG + PROM, rewrite UCFG with protection off (DESTRUCTIVE)\n"
      "  *  or the BOOT button: YonAnn lock auto flash (unprotect, detect board, flash, verify) (DESTRUCTIVE)\n"
      "  #  detect the YonAnn lock board type only\n"
      "  !  toggle auto flash on ESP power-up (default OFF)\n"
      "  B  reboot ESP into download mode (for reflashing)   0  power off target   p  params   h  help\n"
      "research / debug (not needed for normal use):\n"
      "  g  run target, listen UART on ISPDAT/PA1 (60 s)   l  same on ISPCLK/PA0\n"
      "  a  auto scan all protocol variants (read only)   r  one read attempt with current params\n"
      "  m  program memory size (address wrap test)   o  cycle power-off time before entry (250..4000 ms)\n"
      "  v  measure VDD ramp time   e/s/k  toggle write edge / read sample point / single-double key\n"
      "  d  cycle entry delay   c  cycle clock speed\n"
      "  X then Y  ERASE target (old variant)   T  test-write 8 words at 0 (needs blank)\n"
      "  S  SFR probe   b  toggle bank reg 0x1A/0xFA   u  toggle 0x56 unlock   t  cycle erase time\n"
      "  Z then W  ERASE SWEEP (destructive, FCFG-safe)   Z then Q  WRITE SWEEP");
}

}  // namespace

void setup() {
  Serial.setRxBufferSize(8192);
  Serial.begin(115200);
  xTaskCreatePinnedToCore(ledTask, "led", 3072, nullptr, 1, nullptr, 0);
  // SAFETY: if the board is powered externally (batteries in), do NOT drive the L5 pins low.
  // (gpio_reset_pin() would ENABLE pull-ups on these pins and back-power the board to ~2.4 V: avoid it)
  auto release = [](gpio_num_t g) { gpio_set_direction(g, GPIO_MODE_INPUT); gpio_pullup_dis(g); gpio_pulldown_dis(g); };
  release(PIN_VDD); for (int i = 0; i < VDD_EXTRA_N; i++) release(VDD_EXTRA[i]);
  release(PIN_CLK); release(PIN_DAT);
  delay(300);
  if (analogReadMilliVolts(PIN_SENSE) > 1000 && strongSupplyOnL5()) {
    Serial.println("\n!!! external power detected on L5 at boot -> entering BATTERY MODE (L5 not driven)");
    batteryMode();
  }
  gpio_reset_pin(PIN_VDD); gpio_reset_pin(PIN_CLK); gpio_reset_pin(PIN_DAT);
  gpio_set_direction(PIN_VDD, GPIO_MODE_INPUT_OUTPUT);
  gpio_set_drive_capability(PIN_VDD, GPIO_DRIVE_CAP_3);  // max current to power the board
  for (int i = 0; i < VDD_EXTRA_N; i++) {               // extra parallel VDD pins for more current
    gpio_reset_pin(VDD_EXTRA[i]);
    gpio_set_direction(VDD_EXTRA[i], GPIO_MODE_OUTPUT);
    gpio_set_drive_capability(VDD_EXTRA[i], GPIO_DRIVE_CAP_3);
  }
  gpio_set_direction(PIN_CLK, GPIO_MODE_OUTPUT);
  gpio_set_drive_capability(PIN_CLK, GPIO_DRIVE_CAP_1);  // weak: limits current if pins fight
  datDrive();
  gpio_set_drive_capability(PIN_DAT, GPIO_DRIVE_CAP_1);
  powerOff();
  Serial.println("\n=== FMD ISP tool (read; erase/write guarded) ===");
  Serial.println("Board: " BOARD_NAME ". Wiring: " WIRING_TEXT ". Batteries OUT.");
  printParams();
  help();
  pinMode(0, INPUT_PULLUP);                  // BOOT button = flash again
  prefs.begin("isp", false);
  autoOnBoot = prefs.getBool("auto", false);   // default off: flash only by the BOOT button or '*'
  Serial.printf("AUTO FLASH on boot: %s ('!' toggles). Embedded image: %s\n", autoOnBoot ? "ON" : "OFF", LOCK_IMAGE_NAME);
  if (autoOnBoot) { delay(500); doAutoFlash(); }
}

void loop() {
  if (digitalRead(0) == LOW) {               // BOOT button pressed
    delay(50);
    if (digitalRead(0) == LOW) { while (digitalRead(0) == LOW) delay(10); doAutoFlash(); }
  }
  if (!Serial.available()) { delay(10); return; }
  switch (Serial.read()) {
    case 'a': autoScan(); break;
    case 'r': attempt(true); break;
    case 'i': identify(); break;
    case 'm': memSize(); break;
    case 'X': armErase(); break;
    case 'Y': doErase(); break;
    case 'T': testWrite(); break;
    case 'Z': armSweep(); break;
    case 'W': eraseSweep(); break;
    case 'Q': writeSweep(); break;
    case 'U': officialSweep(); break;
    case 'E': fullEraseProm(); break;
    case 'V': dumpWide("--- wide dump ---"); break;
    case 'F': ucfgArmedMs = millis(); Serial.println("!!! UCFG ERASE ARMED: send 'H' within 10 s"); break;
    case 'H': eraseUcfg(); break;
    case 'J': restoreUcfg(); break;
    case 'O': testWriteOfficial(); break;
    case 'K': chipEraseArmedMs = millis(); Serial.println("!!! CHIP ERASE ARMED: send 'C' within 10 s"); break;
    case 'C': chipEraseAll(); break;
    case 'I': Serial.println(fcfgIntact(true) ? "FCFG intact" : "FCFG CHANGED"); break;
    case 'x': statusProbe(); break;
    case 'M': fullMemTest(); break;
    case 'P': programImage(); break;
    case '*': doAutoFlash(); break;
    case '#': {                          // detect the board type only (chip must already have our UCFG)
      if (batteriesInLock()) { Serial.println("BOARD: ERROR batteries in the lock"); break; }
      driveL5Again(); powerOff();
      const int bt = detectBoard();
      Serial.printf("BOARD: %s\n", boardName(bt));
    } break;
    case '!': autoOnBoot = !autoOnBoot; prefs.putBool("auto", autoOnBoot); Serial.printf("AUTO FLASH on boot: %s\n", autoOnBoot ? "ON" : "OFF"); break;
    case 'g': runSync(60); break;
    case 'G': runListen(PIN_DAT, 60); break;
    case 'q': rawEdges(runMs); break;
    case '%': { while (!Serial.available()) delay(1); runMs = (Serial.read() - '0') * 30000 + 1500; Serial.printf("run time %u ms\n", (unsigned)runMs); break; }
    case 'j': pollPins(); break;
    case 'y': eeDump(256); break;
    case '^': freqProbe(); break;
    case '~': sniffLine(30, false); break;   // passive sniff on the DAT pin, 30 s, no pull
    case '`': sniffLine(30, true); break;    // same with the ESP pull-up on

    case 'A': vddMonitor(); break;
    case '&': batteryMode(); break;
    case '@': vddTiming(8000); break;
    case '$': { while (!Serial.available()) delay(1); const int c = Serial.read(); runPulls = (c >= 'a') ? c - 'a' + 10 : c - '0'; Serial.printf("runPulls = %d\n", runPulls); break; }
    case 'N': runPulls = 17; Serial.println("runPulls = 17 (DAT down, CLK 200 kHz)"); break;
    case 'n': runPulls = (runPulls + 1) & 15; Serial.printf("runPulls = %d (bit0 CLK up, bit1 DAT up)\n", runPulls); break;
    case 'l': runListen(PIN_CLK, 60); break;
    case 'L': wrUnlock = (wrUnlock + 1) % 3; Serial.printf("wrUnlock = %d\n", wrUnlock); break;
    case '1': writeConst(0x0000); break;
    case '2': writeConst(0x2AAA); break;
    case '3': writeConst(0x1555); break;
    case 'w': wrSplit = (wrSplit + 1) % 4; Serial.printf("wrSplit = %d\n", wrSplit); break;
    case 'R': wrRelatch = !wrRelatch; Serial.printf("wrRelatch = %s\n", wrRelatch ? "yes" : "no"); break;
    case 'D': dumpState("--- state ---"); break;
    case 'S': sfrProbe(); break;
    case 'b': bankReg = bankReg == 0x1A ? 0xFA : 0x1A; Serial.printf("bank reg 0x%02X\n", bankReg); break;
    case 'u': unlock56 = !unlock56; Serial.printf("unlock 0x56 before erase: %s\n", unlock56 ? "yes" : "no"); break;
    case 't': eraseMs = eraseMs >= 200 ? 50 : eraseMs * 2; Serial.printf("erase time %u ms\n", (unsigned)eraseMs); break;
    case 'o': offMs = offMs >= 4000 ? 250 : offMs * 2; Serial.printf("power-off time %u ms\n", (unsigned)offMs); break;
    case 'v': {
      powerOff(); delay(400);
      const int32_t r = powerOnWait();
      delay(50);
      Serial.printf("VDD ramp to logic high: %d us; pad now %s\n", (int)r, gpio_get_level(PIN_VDD) ? "HIGH" : "LOW");
      powerOff();
      break;
    }
    case 'e': P.writeOnFalling = !P.writeOnFalling; printParams(); break;
    case 's': P.sampleAfterFall = !P.sampleAfterFall; printParams(); break;
    case 'z': clkHighOn = !clkHighOn; Serial.printf("clkHighOn = %d\n", clkHighOn); break;
    case 'k': P.doubleKey = !P.doubleKey; printParams(); break;
    case 'd': P.entryDelayUs = P.entryDelayUs >= 6000 ? 300 : P.entryDelayUs * 2; printParams(); break;
    case 'c': P.halfUs = P.halfUs >= 20 ? 2 : P.halfUs * 2; printParams(); break;
    case '0': powerOff(); Serial.println("target power off"); break;
    case 'p': printParams(); break;
    case 'h': help(); break;
    case 'B':  // reboot into ROM download mode: lets the PC reflash without BOOT/RST buttons
      powerOff();
      Serial.println("rebooting into download mode");
      Serial.flush();
      rebootToDownload();
      break;
    default: break;
  }
}
