// p4-diag.ino - PicoCalc ESP32-P4 diagnostic: checks, one at a time, everything PicoMultiLoader
// needs from a Waveshare ESP32-P4-WIFI6 in the PicoCalc's Pico socket, and says what is wrong.
//
//   1. CHIP   revision, flash, PSRAM, why it last reset (a brownout means a power problem)
//   2. PINS   every PicoCalc line, read with the P4's pull-up and then its pull-down (inputs only,
//             nothing is driven): shows whether the module touches the mainboard
//   3. KBD    the PicoCalc's keyboard/power chip at I2C 0x1F: BIOS version, battery
//   4. LCD    the panel's ID over SPI, then red, green, blue and white screens
//   5. SD     one raw "are you there" command to the card, then mounting at 400 kHz, 4 and 20 MHz
//
// The report goes to the serial port (115200) and, if the LCD works, to the screen. Keys, from the
// PicoCalc or the serial terminal: R runs everything again, L the LCD test, S the SD test.
//
// Pin map: PicoMultiLoader esp32p4/main/board.h (from emu8 tools/picocalc-p4-bringup).
// Build:  tools/p4-diag/build.sh   ->  build-p4-diag/p4-diag-full.bin (flash at 0x0)

#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <SD.h>
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_system.h"
#include "esp_ldo_regulator.h"
#include "hal/usb_serial_jtag_ll.h"
#include "driver/gpio.h"
#include "uifont.h"

#define DIAG_VERSION "1.0"

//                       Pico pin   P4 GPIO
#define LCD_SCK    3   // GP10
#define LCD_MOSI   2   // GP11
#define LCD_MISO   8   // GP12
#define LCD_CS     7   // GP13
#define LCD_DC    24   // GP14  (USB-Serial-JTAG D- pad, released below)
#define LCD_RST   25   // GP15  (USB-Serial-JTAG D+ pad)
#define KBD_SDA   50   // GP6
#define KBD_SCL   49   // GP7
#define SD_MISO   48   // GP16
#define SD_CS     47   // GP17
#define SD_SCK    46   // GP18
#define SD_MOSI   33   // GP19
#define AUD_L     23   // GP26
#define AUD_R     22   // GP27
#define KBD_ADDR  0x1F
#define W 320
#define H 320

static SPIClass lcdSPI(FSPI);
static SPIClass sdSPI(HSPI);
static uint16_t *fb;
static esp_ldo_channel_handle_t ldo4;
static esp_err_t ldo4Err = ESP_FAIL;
static bool lcdUp;

// ---------------------------------------------------------------- the report
enum { LV_OK, LV_WARN, LV_FAIL, LV_INFO };
struct Line { uint8_t level; char text[48]; };
static Line lines[40];
static int nLines;
static bool kbdOk, sdOk, pinsOk, chipOk, kbdLinesUp;
static int sdR1 = -1;             // reply to CMD0: 0x01 = card answered, 0xFF = nothing, -1 = not run
static uint32_t sdBestKhz;

static void report(uint8_t level, const char *fmt, ...) {
  char b[160];
  va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
  static const char *tag[] = {"  OK  ", " WARN ", " FAIL ", "      "};
  Serial.printf("[%s] %s\n", tag[level], b);
  if (nLines < (int)(sizeof lines / sizeof lines[0])) {
    lines[nLines].level = level;
    strlcpy(lines[nLines].text, b, sizeof lines[nLines].text);
    nLines++;
  }
}

// ---------------------------------------------------------------- 1. chip
// (no Wi-Fi here: read the MAC from eFuse)
#include "esp_mac.h"
static const char *macStr() {
  static char s[20];
  uint8_t m[6] = {0};
  esp_read_mac(m, ESP_MAC_BASE);
  snprintf(s, sizeof s, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return s;
}

static const char *resetName(esp_reset_reason_t r) {
  switch (r) {
  case ESP_RST_POWERON: return "power on";
  case ESP_RST_EXT: return "reset pin";
  case ESP_RST_SW: return "software";
  case ESP_RST_PANIC: return "crash (panic)";
  case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: return "watchdog";
  case ESP_RST_BROWNOUT: return "BROWNOUT (supply voltage dropped)";
  case ESP_RST_DEEPSLEEP: return "deep sleep";
  default: return "other";
  }
}

static void testChip() {
  Serial.println("\n--- 1. CHIP ---");
  esp_chip_info_t ci;
  esp_chip_info(&ci);
  uint32_t flash = 0;
  esp_flash_get_size(NULL, &flash);
  int major = ci.revision / 100, minor = ci.revision % 100;
  chipOk = true;
  report(major >= 3 ? LV_OK : LV_FAIL, "ESP32-P4 revision v%d.%d, %d cores", major, minor, ci.cores);
  if (major < 3) {
    report(LV_INFO, "  PML builds need v3.x: this chip needs v1.x builds");
    chipOk = false;
  }
  report(flash >= 16u << 20 ? LV_OK : LV_FAIL, "Flash %u MB", (unsigned)(flash >> 20));
  report(ESP.getPsramSize() ? LV_OK : LV_FAIL, "PSRAM %u MB", (unsigned)(ESP.getPsramSize() >> 20));
  if (!ESP.getPsramSize()) chipOk = false;
  esp_reset_reason_t rr = esp_reset_reason();
  report(rr == ESP_RST_BROWNOUT ? LV_FAIL : LV_INFO, "Last reset: %s", resetName(rr));
  report(LV_INFO, "MAC %s", macStr());
}


// ---------------------------------------------------------------- 2. pins
// GPIO24/25 come out of reset as the USB-Serial-JTAG pads with a pull-up on D+.
static void releaseUsbJtagPads() {
  USB_SERIAL_JTAG.conf0.pad_pull_override = 1;
  USB_SERIAL_JTAG.conf0.dp_pullup = 0;
  USB_SERIAL_JTAG.conf0.dm_pullup = 0;
  usb_serial_jtag_ll_phy_enable_pad(false);
}

// GPIO39..48 are powered by the P4's internal LDO channel 4 on this module: the SD lines need it.
static void ldo4On() {
  if (ldo4) return;
  esp_ldo_channel_config_t c = {};
  c.chan_id = 4;
  c.voltage_mv = 3300;
  ldo4Err = esp_ldo_acquire_channel(&c, &ldo4);
}

// 'U' follows the pulls (nothing drives it: an input, or not connected)
// 'H' high even with the pull-down (pulled or driven high from outside)
// 'L' low even with the pull-up (pulled low or shorted to ground)
static char probe(int pin) {
  pinMode(pin, INPUT_PULLUP);   delayMicroseconds(300);
  int up = digitalRead(pin);
  pinMode(pin, INPUT_PULLDOWN); delayMicroseconds(300);
  int down = digitalRead(pin);
  pinMode(pin, INPUT);
  if (up && !down) return 'U';
  if (up && down) return 'H';
  if (!up && !down) return 'L';
  return '?';
}

struct PinDef { const char *name; int gpio; const char *pico; };
static const PinDef kPins[] = {
  {"KBD SDA", KBD_SDA, "GP6"},  {"KBD SCL", KBD_SCL, "GP7"},
  {"LCD SCK", LCD_SCK, "GP10"}, {"LCD MOSI", LCD_MOSI, "GP11"}, {"LCD MISO", LCD_MISO, "GP12"},
  {"LCD CS", LCD_CS, "GP13"},   {"LCD DC", LCD_DC, "GP14"},     {"LCD RST", LCD_RST, "GP15"},
  {"SD MISO", SD_MISO, "GP16"}, {"SD CS", SD_CS, "GP17"},       {"SD SCK", SD_SCK, "GP18"},
  {"SD MOSI", SD_MOSI, "GP19"}, {"AUDIO L", AUD_L, "GP26"},     {"AUDIO R", AUD_R, "GP27"},
};

static void testPins() {
  Serial.println("\n--- 2. PINS (U = follows the pulls, H = held high, L = held low) ---");
  releaseUsbJtagPads();
  ldo4On();
  report(ldo4Err == ESP_OK ? LV_OK : LV_FAIL, "IO LDO 4 (SD pins' supply) 3.3 V: %s", esp_err_to_name(ldo4Err));
  delay(5);
  char row[80] = "", st[16];
  int n = 0, low = 0;
  char sda = 0, scl = 0;
  for (auto &p : kPins) {
    char s = probe(p.gpio);
    if (p.gpio == KBD_SDA) sda = s;
    if (p.gpio == KBD_SCL) scl = s;
    // SD MISO is driven by the card itself, which may hold it low after a reset.
    if (s == 'L' && p.gpio != SD_MISO) low++;
    Serial.printf("         %-9s GPIO%-2d (%-4s) %c\n", p.name, p.gpio, p.pico, s);
    snprintf(st, sizeof st, "%s%s=%c", n % 4 ? " " : "", p.name, s);
    strlcat(row, st, sizeof row);
    if (++n % 4 == 0) { report(LV_INFO, "%s", row); row[0] = 0; }
  }
  if (row[0]) report(LV_INFO, "%s", row);
  // The mainboard pulls the keyboard I2C lines up: seeing that proves the module reaches it.
  kbdLinesUp = sda == 'H' && scl == 'H';
  pinsOk = kbdLinesUp && low == 0;
  report(kbdLinesUp ? LV_OK : LV_FAIL, "I2C lines pulled up by the mainboard: %s", kbdLinesUp ? "yes" : "NO");
  if (low) report(LV_WARN, "%d line(s) held low: short, or a part pulling it down", low);
}

// ---------------------------------------------------------------- 3. keyboard / BIOS
static int kbdRead(uint8_t reg, uint8_t *out, int n) {
  Wire.beginTransmission(KBD_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission() != 0) return -1;
  delayMicroseconds(2000);               // the STM32 needs a turnaround before the read
  if (Wire.requestFrom((uint8_t)KBD_ADDR, (uint8_t)n) != n) return -1;
  for (int i = 0; i < n; i++) out[i] = Wire.read();
  return n;
}
static void kbdWrite(uint8_t reg, uint8_t v) {
  Wire.beginTransmission(KBD_ADDR);
  Wire.write(reg | 0x80); Wire.write(v);
  Wire.endTransmission();
}
static bool kbdTry(int sda, int scl, uint32_t hz) {
  Wire.end();
  Wire.begin(sda, scl, hz);
  for (int i = 0; i < 3; i++) {
    Wire.beginTransmission(KBD_ADDR);
    if (Wire.endTransmission() == 0) return true;
    delay(50);
  }
  return false;
}

static void testKbd() {
  Serial.println("\n--- 3. KEYBOARD / BIOS (I2C 0x1F) ---");
  kbdOk = kbdTry(KBD_SDA, KBD_SCL, 10000) || kbdTry(KBD_SDA, KBD_SCL, 100000);
  if (!kbdOk && kbdTry(KBD_SCL, KBD_SDA, 10000)) {
    report(LV_FAIL, "Keyboard answers only with SDA/SCL swapped");
    kbdTry(KBD_SDA, KBD_SCL, 10000);
    return;
  }
  if (!kbdOk) {
    report(LV_FAIL, "Keyboard chip does not answer at 0x1F");
    Wire.end(); Wire.begin(KBD_SDA, KBD_SCL, 10000);
    char found[64] = "";
    for (uint8_t a = 1; a < 127; a++) {
      Wire.beginTransmission(a);
      if (Wire.endTransmission() == 0) {
        char t[8]; snprintf(t, sizeof t, " 0x%02X", a); strlcat(found, t, sizeof found);
      }
    }
    report(LV_INFO, "I2C scan:%s", found[0] ? found : " nothing");
    return;
  }
  uint8_t r[2];
  int ver = kbdRead(0x01, r, 2) == 2 ? r[1] : -1;
  int bat = kbdRead(0x0B, r, 2) == 2 ? r[1] : -1;
  report(LV_OK, "Keyboard chip answers, BIOS %d.%d (0x%02X)", ver < 0 ? 0 : ver >> 4, ver < 0 ? 0 : ver & 15, ver < 0 ? 0 : ver);
  if (bat >= 0) report(LV_INFO, "Battery %d%%%s", bat & 0x7F, bat & 0x80 ? " (charging)" : "");
  kbdWrite(0x0A, 0xFF);                  // LCD backlight full, so the colour test is visible
}

// ---------------------------------------------------------------- 4. LCD
static inline void lcdCmd(uint8_t c) { digitalWrite(LCD_DC, LOW); lcdSPI.write(c); digitalWrite(LCD_DC, HIGH); }
static const uint8_t kInit[] = {         // ST7365P, as in PicoMultiLoader esp32p4/main/lcd_bus.c
  0xE0, 15, 0x00,0x03,0x09,0x08,0x16,0x0A,0x3F,0x78,0x4C,0x09,0x0A,0x08,0x16,0x1A,0x0F,
  0xE1, 15, 0x00,0x16,0x19,0x03,0x0F,0x05,0x32,0x45,0x46,0x04,0x0E,0x0D,0x35,0x37,0x0F,
  0xC0, 2, 0x17,0x15,  0xC1, 1, 0x41,  0xC5, 3, 0x00,0x12,0x80,  0x36, 1, 0x48,  0x3A, 1, 0x55,
  0xB0, 1, 0x00,  0xB1, 1, 0xA0,  0x21, 0,  0xB4, 1, 0x02,  0xB6, 3, 0x02,0x02,0x3B,
  0xB7, 1, 0xC6,  0xE9, 1, 0x00,  0xF7, 4, 0xA9,0x51,0x2C,0x82,
};

static inline uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
static void lcdPush() {
  if (!lcdUp || !fb) return;
  lcdSPI.beginTransaction(SPISettings(20000000, MSBFIRST, SPI_MODE0));
  const uint8_t ca[4] = {0, 0, (W - 1) >> 8, (W - 1) & 0xFF}, ra[4] = {0, 0, (H - 1) >> 8, (H - 1) & 0xFF};
  lcdCmd(0x2A); lcdSPI.writeBytes(ca, 4);
  lcdCmd(0x2B); lcdSPI.writeBytes(ra, 4);
  lcdCmd(0x2C);
  lcdSPI.writePixels(fb, W * H * 2);
  lcdSPI.endTransaction();
}
static void fill(int x, int y, int w, int h, uint16_t c) {
  if (!fb) return;
  for (int j = y; j < y + h && j < H; j++)
    for (int i = x; i < x + w && i < W; i++) fb[j * W + i] = c;
}
static void text(int x, int y, const char *s, uint16_t c) {
  if (!fb) return;
  for (; *s && x < W - 6; s++, x += 7) {
    uint8_t ch = (uint8_t)*s;
    if (ch < 0x20 || ch > 0x7E) ch = '?';
    const uint8_t *g = &UIFONT_7X13[(ch - 0x20) * 13];
    for (int r = 0; r < 13; r++)
      for (int b = 0; b < 8; b++)
        if ((g[r] & (0x80 >> b)) && y + r < H) fb[(y + r) * W + x + b] = c;
  }
}

// RDDID (0x04): the panel's ID, read back on MISO. A reply proves the clock, data and DC lines
// reach the panel; no reply is not conclusive (some panels do not drive MISO).
static void lcdReadId(uint8_t id[4]) {
  lcdSPI.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
  lcdCmd(0x04);
  for (int i = 0; i < 4; i++) id[i] = lcdSPI.transfer(0);
  lcdSPI.endTransaction();
}

static void testLcd() {
  Serial.println("\n--- 4. LCD ---");
  releaseUsbJtagPads();
  // Set up every time: the pin test (R) takes the pins away from the SPI bus.
  lcdSPI.end();
  pinMode(LCD_CS, OUTPUT);  digitalWrite(LCD_CS, LOW);     // held low for good, as in the loader
  pinMode(LCD_DC, OUTPUT);  digitalWrite(LCD_DC, HIGH);
  pinMode(LCD_RST, OUTPUT); digitalWrite(LCD_RST, HIGH);
  lcdSPI.begin(LCD_SCK, LCD_MISO, LCD_MOSI, -1);
  gpio_pulldown_en((gpio_num_t)LCD_MISO);                  // no reply reads 0x00, not noise
  lcdUp = fb != NULL;
  digitalWrite(LCD_RST, LOW); delay(10); digitalWrite(LCD_RST, HIGH); delay(150);
  uint8_t id[4];
  lcdReadId(id);
  bool idReply = (id[0] | id[1] | id[2] | id[3]) != 0 && (id[0] & id[1] & id[2] & id[3]) != 0xFF;
  // A known-good PicoCalc reads FF FF FF FF here too: watch the colours instead.
  report(idReply ? LV_OK : LV_INFO, "Panel ID read: %02X %02X %02X %02X%s", id[0], id[1], id[2], id[3],
         idReply ? "" : " (normal: judge by colours)");
  lcdSPI.beginTransaction(SPISettings(20000000, MSBFIRST, SPI_MODE0));
  for (size_t i = 0; i < sizeof kInit;) {
    uint8_t cmd = kInit[i++], n = kInit[i++];
    lcdCmd(cmd); if (n) lcdSPI.writeBytes(&kInit[i], n); i += n;
  }
  lcdCmd(0x11); delay(120);
  lcdCmd(0x29); delay(20);
  lcdSPI.endTransaction();
  const uint16_t c[4] = {rgb(255, 0, 0), rgb(0, 255, 0), rgb(0, 0, 255), 0xFFFF};
  const char *cn[4] = {"RED", "GREEN", "BLUE", "WHITE"};
  Serial.print("         Showing:");
  for (int i = 0; i < 4; i++) {
    fill(0, 0, W, H, c[i]);
    text(130, 150, cn[i], i == 3 ? 0 : 0xFFFF);
    lcdPush();
    Serial.printf(" %s", cn[i]);
    delay(700);
  }
  Serial.println();
  report(LV_INFO, "LCD test sent: red, green, blue, white");
}

// ---------------------------------------------------------------- 5. SD
// CMD0 by hand at 400 kHz: the first byte the card sends back. 0x01 = it is there and idle.
static int sdCmd0() {
  sdSPI.end();
  sdSPI.begin(SD_SCK, SD_MISO, SD_MOSI, -1);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
  sdSPI.beginTransaction(SPISettings(400000, MSBFIRST, SPI_MODE0));
  for (int i = 0; i < 10; i++) sdSPI.transfer(0xFF);   // 80 clocks with CS high
  digitalWrite(SD_CS, LOW);
  const uint8_t cmd0[6] = {0x40, 0, 0, 0, 0, 0x95};
  for (uint8_t b : cmd0) sdSPI.transfer(b);
  int r = 0xFF;
  for (int i = 0; i < 10 && r == 0xFF; i++) r = sdSPI.transfer(0xFF);
  digitalWrite(SD_CS, HIGH);
  sdSPI.transfer(0xFF);
  sdSPI.endTransaction();
  sdSPI.end();
  return r;
}

static void testSd() {
  Serial.println("\n--- 5. SD CARD ---");
  ldo4On();
  SD.end();
  sdR1 = sdCmd0();
  if (sdR1 == 0x01) report(LV_OK, "Card answers (CMD0 reply 0x01)");
  else if (sdR1 == 0xFF) report(LV_FAIL, "No reply from the card (MISO stays high)");
  else if (sdR1 == 0x00) report(LV_FAIL, "MISO stuck low (reply 0x00)");
  else report(LV_INFO, "Card answers (CMD0 reply 0x%02X)", sdR1);   // a known-good card gave 0x3F

  static const uint32_t khz[3] = {400, 4000, 20000};
  sdOk = false;
  sdBestKhz = 0;
  for (uint32_t k : khz) {
    SD.end();
    sdSPI.end();
    sdSPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
    bool ok = SD.begin(SD_CS, sdSPI, k * 1000, "/sd", 4);
    Serial.printf("         mount at %5lu kHz: %s\n", (unsigned long)k, ok ? "ok" : "failed");
    if (ok) { sdOk = true; sdBestKhz = k; }
  }
  if (!sdOk) { report(LV_FAIL, "SD card does not mount at any speed"); return; }
  if (sdBestKhz < 20000) report(LV_WARN, "SD mounts only up to %lu kHz (loader uses 20 MHz)", (unsigned long)sdBestKhz);
  const char *type = SD.cardType() == CARD_SDHC ? "SDHC/SDXC" : SD.cardType() == CARD_SD ? "SD" : "MMC/other";
  report(LV_OK, "SD %s %llu MB, mounted at 20 MHz: %s", type, SD.cardSize() >> 20, sdBestKhz >= 20000 ? "yes" : "no");
  File root = SD.open("/");
  int files = 0;
  for (File f = root.openNextFile(); f; f = root.openNextFile()) files++;
  report(LV_INFO, "Root folder: %d entries", files);
  // Read speed: the first big file on the card, up to 1 MB.
  root = SD.open("/");
  for (File f = root.openNextFile(); f; f = root.openNextFile()) {
    if (f.isDirectory() || f.size() < 256 * 1024) continue;
    static uint8_t buf[8192];
    uint32_t t0 = millis(), got = 0;
    while (got < 1024 * 1024) { int n = f.read(buf, sizeof buf); if (n <= 0) break; got += n; }
    uint32_t ms = millis() - t0;
    report(LV_INFO, "Read %lu KB in %lu ms", (unsigned long)(got >> 10), (unsigned long)ms);
    break;
  }
}

// ---------------------------------------------------------------- verdict
static void verdict() {
  Serial.println("\n--- RESULT ---");
  if (!chipOk) {
    report(LV_FAIL, "Chip: see CHIP above");
  } else if (!kbdLinesUp && !kbdOk) {
    report(LV_FAIL, "Module not reaching the mainboard:");
    report(LV_INFO, "  is the PicoCalc switched on? Re-seat the");
    report(LV_INFO, "  module (pin 1 at the USB end), check pins");
  } else if (!kbdOk && !sdOk) {
    // Seen on a known-good unit with the PicoCalc off and the module on
    // USB only: I2C reads high, SD lines read low, nothing answers.
    report(LV_FAIL, "Keyboard and SD both silent: the PicoCalc");
    report(LV_INFO, "  is probably OFF. Press its power button");
    report(LV_INFO, "  (USB on the module alone does not power");
    report(LV_INFO, "  the mainboard), then press R. Still the");
    report(LV_INFO, "  same? Re-seat the module, check the pins");
  } else if (!kbdOk) {
    report(LV_FAIL, "I2C pulled up but keyboard silent: BIOS?");
  } else if (!sdOk && sdR1 == 0xFF) {
    report(LV_FAIL, "SD silent: card seated? try another card,");
    report(LV_INFO, "  re-seat the module (GP16-19 contacts)");
  } else if (!sdOk) {
    report(LV_FAIL, "Card answers but won't mount: format it");
    report(LV_INFO, "  FAT32 (MBR), or try another card");
  } else if (sdBestKhz < 20000) {
    report(LV_WARN, "SD works only slowly: try another card");
  } else {
    report(LV_OK, "All tests passed. If the screen showed the");
    report(LV_INFO, "  colours, the hardware is fine for PML.");
    report(LV_INFO, "  Screen stayed black? Then the LCD lines");
    report(LV_INFO, "  (GP10-15) are the problem: re-seat it");
  }
  Serial.println("\nPlease copy everything above into your reply.");
  Serial.println("Keys: R = run again, L = LCD test, S = SD test");
}

static void drawReport() {
  if (!lcdUp) return;
  const uint16_t col[4] = {rgb(0, 220, 0), rgb(255, 200, 0), rgb(255, 60, 60), rgb(200, 200, 200)};
  fill(0, 0, W, H, rgb(0, 0, 40));
  text(4, 2, "PicoCalc ESP32-P4 diagnostic " DIAG_VERSION, rgb(255, 220, 0));
  int y = 18;
  for (int i = 0; i < nLines && y < H - 28; i++, y += 13) text(4, y, lines[i].text, col[lines[i].level]);
  text(4, H - 14, "R run again   L LCD   S SD card", rgb(160, 160, 160));
  lcdPush();
}

static void runAll() {
  nLines = 0;
  Serial.println("\n===== PicoCalc ESP32-P4 diagnostic " DIAG_VERSION " =====");
  testChip();
  testPins();
  testKbd();
  testLcd();
  testSd();
  verdict();
  drawReport();
}

void setup() {
  Serial.begin(115200);
  delay(1500);                            // time to open the serial terminal
  fb = (uint16_t *)ps_malloc(W * H * 2);
  if (!fb) fb = (uint16_t *)malloc(W * H * 2);
  if (!fb) Serial.println("No memory for the screen: serial report only");
  runAll();
}

static int readKey() {
  if (Serial.available()) return Serial.read();
  static uint32_t last;
  if (kbdOk && millis() - last > 30) {
    last = millis();
    uint8_t r[2];
    if (kbdRead(0x09, r, 2) == 2 && r[0] == 1 && r[1]) return r[1];
  }
  return -1;
}

void loop() {
  int k = readKey();
  if (k == 'r' || k == 'R') runAll();
  else if (k == 'l' || k == 'L') { nLines = 0; testLcd(); drawReport(); }
  else if (k == 's' || k == 'S') { nLines = 0; testSd(); drawReport(); }
  delay(10);
}
