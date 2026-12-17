/*
 * LiveImager Remote — Waveshare ESP32-C6-Touch-AMOLED-2.16
 * (480x480 AMOLED, touch, AXP2101 battery management, PCF85063 RTC)
 *
 *  - Advertises over Bluetooth LE so the phone can find it and pair.
 *  - Face 1 "Audio": touch buttons Play/Pause, Previous, Next, Volume +/-,
 *    Mute, sent to the phone as a BLE media remote (HID).
 *  - Face 3 "Clock" (iOS Lock Screen style, amber): date, large time and a
 *    "Now Playing" card. Swipe left = next song, swipe right = previous
 *    song. Circle clockwise / counter-clockwise = next / previous page.
 *    Tap = back to the media page.
 *    Time comes from the phone and is kept in the battery-backed RTC.
 *  - Side buttons: +/KEY = Volume +, BOOT/- = Volume -, PWR = Play/Pause.
 *  - Swipe left/right to switch faces. After 10 s without activity the
 *    clock is shown.
 *
 *  The ESP32-C6 has Bluetooth LE only (no Classic Bluetooth / A2DP), so the
 *  remote controls the phone's player; it does not stream audio itself.
 *
 *  Song title: iPhone via Apple Media Service (automatic). Android/apps:
 *  write UTF-8 text to characteristic 7F1E0002-5A7C-4B8E-9F3D-2C6A1B0E4D10.
 *  Serial (115200): "T 2026-12-05 18:30:00" sets the clock by hand.
 *
 *  Libraries: NimBLE-Arduino (>= 2.1), LovyanGFX (>= 1.2), XPowersLib.
 *  Board: "ESP32C6 Dev Module", USB CDC On Boot: Enabled.
 */
#include <Arduino.h>
#include <Wire.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include <LovyanGFX.hpp>
#include "clock_font.h"
#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>
#include <Preferences.h>
#include <math.h>
#include <sys/time.h>
#include <time.h>
#include "config.h"
#include "ui_types.h"

#if !defined(LGFX_USE_QSPI)
#error "This sketch needs QSPI support (ESP32 Arduino core 3.x)."
#endif

static constexpr int W = 480, H = 480, CX = 240, CY = 240;

// ---------------------------------------------------------------------------
// Display: CO5300 AMOLED over QSPI, with Waveshare's init sequence
// ---------------------------------------------------------------------------
struct Panel_WS216 : public lgfx::Panel_CO5300 {
  const uint8_t* getInitCommands(uint8_t listno) const override {
    static constexpr uint8_t list0[] = {
        0x11, 0x80, 255,              // sleep out, wait
        0x00, 0x80, 120,              // (nop) extra wait
        0xFE, 1, 0x20,                // page 0x20 settings
        0x19, 1, 0x10,
        0x1C, 1, 0xA0,
        0xFE, 1, 0x00,                // back to page 0
        0xC4, 1, 0x80,
        0x3A, 1, 0x55,                // 16 bit / pixel
        0x35, 1, 0x00,                // tearing effect on
        0x36, 1, LCD_MADCTL,
        0x53, 1, 0x20,
        0x51, 1, 0xFF,
        0x63, 1, 0xFF,
        0x2A, 4, 0x00, 0x00, 0x01, 0xDF,  // columns 0..479
        0x2B, 4, 0x00, 0x00, 0x01, 0xDF,  // rows 0..479
        0x29, 0x80, 100,              // display on
        0xFF, 0xFF};
    return listno == 0 ? list0 : nullptr;
  }

  // Keep Waveshare's orientation (LovyanGFX would otherwise reset it).
  void setRotation(uint_fast8_t r) override {
    Panel_AMOLED::setRotation(r);
    startWrite();
    write_cmd(0x36);
    _bus->writeCommand(LCD_MADCTL, 8);
    _bus->wait();
    cs_control(true);
    endWrite();
  }
};

class LGFX : public lgfx::LGFX_Device {
  Panel_WS216 panel;
  lgfx::Bus_SPI bus;

 public:
  LGFX() {
    {
      auto cfg = bus.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 40000000;
      cfg.freq_read = 20000000;
      cfg.pin_sclk = PIN_LCD_SCLK;
      cfg.pin_io0 = PIN_LCD_D0;
      cfg.pin_io1 = PIN_LCD_D1;
      cfg.pin_io2 = PIN_LCD_D2;
      cfg.pin_io3 = PIN_LCD_D3;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      bus.config(cfg);
      panel.setBus(&bus);
    }
    {
      auto cfg = panel.config();
      cfg.pin_cs = PIN_LCD_CS;
      cfg.pin_rst = -1;  // reset is done by switching the power chip's ALDO3
      cfg.panel_width = cfg.memory_width = W;
      cfg.panel_height = cfg.memory_height = H;
      cfg.offset_x = cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable = false;
      cfg.bus_shared = false;
      panel.config(cfg);
    }
    setPanel(&panel);
  }
};

static LGFX lcd;
static LGFX_Sprite cv(&lcd);  // 480x480 frame buffer, 4-bit palette (113 KB)

// Palette (16 colours). Drawing uses these index numbers.
enum : int {
  C_BG, C_RING, C_BTN, C_ACCENT, C_PLAY, C_TEXT, C_DIM, C_WARN,
  C_PLAY_BG, C_FLASH_BG, C_PAIR_BG, C_GHOST, C_PULSE, C_AMBER, C_AMBER_BG, C_SPARE2
};
static uint32_t PALETTE[16] = {
    0x000000, 0x1A1F2B, 0x232A38, 0x3D7BFF, 0x2ECC71, 0xFFFFFF, 0x7A8394, 0xFF6B4A,
    0x1E3B2C, 0x101828, 0x14213D, 0x30384A, 0x3D7BFF, 0xFFC107, 0x3A2C08, 0x000000};

// RGB565 (byte-swapped, as the panel expects) for each palette entry.
static uint16_t palette565[16];

static void setPaletteEntry(int i, uint32_t rgb) {
  PALETTE[i] = rgb;
  uint8_t r = rgb >> 16, g = rgb >> 8, b = rgb;
  uint16_t v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
  palette565[i] = (v >> 8) | (v << 8);
}

// Send the 4-bit frame buffer to the panel. It is converted to 16-bit colour
// here in strips, because the AMOLED driver cannot take 4-bit data directly.
static constexpr int STRIP_ROWS = 16;
static uint16_t stripBuf[W * STRIP_ROWS];

static void pushFrame() {
  const uint8_t* fb = (const uint8_t*)cv.getBuffer();
  if (!fb) return;
  lcd.startWrite();
  for (int y = 0; y < H; y += STRIP_ROWS) {
    const uint8_t* src = fb + (size_t)y * (W / 2);
    uint16_t* dst = stripBuf;
    for (int i = 0; i < W * STRIP_ROWS / 2; i++) {
      uint8_t two = src[i];
      *dst++ = palette565[two >> 4];    // first pixel: high nibble
      *dst++ = palette565[two & 0x0F];  // second pixel: low nibble
    }
    lcd.pushImage(0, y, W, STRIP_ROWS, (const lgfx::swap565_t*)stripBuf);
  }
  lcd.endWrite();
}

// ---------------------------------------------------------------------------
// Power chip (AXP2101) and battery
// ---------------------------------------------------------------------------
static XPowersAXP2101 pmu;
static bool pmuOk = false;
static int batteryPercent = -1;  // -1 = no battery
static bool batteryCharging = false;

static void setupPower() {
  pmuOk = pmu.init(Wire, PIN_I2C_SDA, PIN_I2C_SCL, AXP2101_SLAVE_ADDRESS);
  if (!pmuOk) {
    Serial.println("AXP2101 not found");
    return;
  }
  // Same settings as Waveshare's demo.
  pmu.setVbusCurrentLimit(XPOWERS_AXP2101_VBUS_CUR_LIM_2000MA);
  if (pmu.getDC1Voltage() != 3300) pmu.setDC1Voltage(3300);
  if (pmu.getALDO1Voltage() != 3300) pmu.setALDO1Voltage(3300);
  if (pmu.getALDO2Voltage() != 3300) pmu.setALDO2Voltage(3300);
  if (pmu.getALDO3Voltage() != 3300) pmu.setALDO3Voltage(3300);
  if (pmu.getALDO4Voltage() != 3300) pmu.setALDO4Voltage(3300);
  pmu.setPrechargeCurr(XPOWERS_AXP2101_PRECHARGE_50MA);
  pmu.setChargerConstantCurr(XPOWERS_AXP2101_CHG_CUR_500MA);
  pmu.setChargerTerminationCurr(XPOWERS_AXP2101_CHG_ITERM_50MA);
  pmu.enableBattDetection();
  pmu.enableBattVoltageMeasure();

  // PWR key short press -> interrupt flag we poll
  pmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
  pmu.clearIrqStatus();
  pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ);

  // Display reset: switch its supply (ALDO3) off and on again.
  pmu.enableALDO3();
  delay(100);
  pmu.disableALDO3();
  delay(100);
  pmu.enableALDO3();
  delay(100);
}

static void readBattery() {
  if (!pmuOk) return;
  if (pmu.isBatteryConnect()) {
    batteryPercent = constrain(pmu.getBatteryPercent(), 0, 100);
    batteryCharging = pmu.isCharging();
  } else {
    batteryPercent = -1;
    batteryCharging = false;
  }
}

// ---------------------------------------------------------------------------
// Real-time clock (PCF85063 at 0x51): keeps the time while switched off
// ---------------------------------------------------------------------------
static constexpr uint8_t RTC_ADDR = 0x51;
static uint8_t bcd2bin(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
static uint8_t bin2bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

static void rtcSave(const struct tm& t) {
  Wire.beginTransmission(RTC_ADDR);
  Wire.write(0x04);  // seconds register (writing it clears the "stopped" flag)
  Wire.write(bin2bcd(t.tm_sec));
  Wire.write(bin2bcd(t.tm_min));
  Wire.write(bin2bcd(t.tm_hour));
  Wire.write(bin2bcd(t.tm_mday));
  Wire.write(t.tm_wday);
  Wire.write(bin2bcd(t.tm_mon + 1));
  Wire.write(bin2bcd((t.tm_year + 1900) % 100));
  Wire.endTransmission();
}

// Fills d[] in Current Time format (year LE, month, day, h, m, s). False if unset.
static bool rtcRead(uint8_t d[7]) {
  Wire.beginTransmission(RTC_ADDR);
  Wire.write(0x04);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)RTC_ADDR, 7) != 7) return false;
  uint8_t r[7];
  for (int i = 0; i < 7; i++) r[i] = Wire.read();
  if (r[0] & 0x80) return false;  // oscillator was stopped: time not valid
  int year = 2000 + bcd2bin(r[6]);
  if (year < 2024) return false;
  d[0] = year & 0xFF;
  d[1] = year >> 8;
  d[2] = bcd2bin(r[5] & 0x1F);
  d[3] = bcd2bin(r[3] & 0x3F);
  d[4] = bcd2bin(r[2] & 0x3F);
  d[5] = bcd2bin(r[1] & 0x7F);
  d[6] = bcd2bin(r[0] & 0x7F);
  return true;
}

// ---------------------------------------------------------------------------
// Touch (CST9220 at 0x5A), read the same way as Waveshare's demo
// ---------------------------------------------------------------------------
static constexpr uint8_t TOUCH_ADDR = 0x5A;

static void setupTouch() {
  pinMode(PIN_TOUCH_RST, OUTPUT);
  digitalWrite(PIN_TOUCH_RST, HIGH);
  delay(20);
  digitalWrite(PIN_TOUCH_RST, LOW);
  delay(20);
  digitalWrite(PIN_TOUCH_RST, HIGH);
  delay(200);
  pinMode(PIN_TOUCH_INT, INPUT_PULLUP);
}

static bool readTouch(int& x, int& y) {
  Wire.beginTransmission(TOUCH_ADDR);
  Wire.write(0xD0);
  Wire.write(0x00);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)TOUCH_ADDR, 10) != 10) return false;
  uint8_t d[10];
  for (int i = 0; i < 10; i++) d[i] = Wire.read();
  if (d[6] != 0xAB) return false;
  if ((d[5] & 0x7F) == 0) return false;   // no finger
  if ((d[0] & 0x0F) != 0x06) return false;  // not "pressed"
  int a = (d[1] << 4) | (d[3] >> 4);
  int b = (d[2] << 4) | (d[3] & 0x0F);
  x = TOUCH_SWAP_XY ? b : a;
  y = TOUCH_SWAP_XY ? a : b;
  if (TOUCH_INVERT_X) x = W - 1 - x;
  if (TOUCH_INVERT_Y) y = H - 1 - y;
  x = constrain(x, 0, W - 1);
  y = constrain(y, 0, H - 1);
  return true;
}

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Media buttons (HID Consumer Control usage codes)
// ---------------------------------------------------------------------------

// Square touch buttons: x, y = centre, r = half the side length.
struct MediaButton {
  Icon icon;
  uint16_t usage;
  int16_t x, y, r;
  bool repeat;
  const char* name;
};

static const MediaButton BUTTONS[] = {
    {IC_PLAY, 0x00CD, 240, 220, 84, false, "Play/Pause"},
    {IC_PREV, 0x00B6, 84, 220, 66, false, "Previous"},
    {IC_NEXT, 0x00B5, 396, 220, 66, false, "Next"},
    {IC_MUTE, 0x00E2, 240, 376, 48, false, "Mute"},
};
static const int BUTTON_COUNT = sizeof(BUTTONS) / sizeof(BUTTONS[0]);
static const int BTN_PLAY_INDEX = 0;
static const int BTN_NEXT_INDEX = 2;
static const int BTN_PREV_INDEX = 1;

// Volume is only on the side buttons (not on screen).
static constexpr uint16_t USAGE_VOLUP = 0x00E9;
static constexpr uint16_t USAGE_VOLDN = 0x00EA;

// Switch to the clock after this long without touches or button presses.
static constexpr uint32_t IDLE_TO_CLOCK_MS = 10000;

// Consumer Control report, ID 1: one 16-bit usage (array style).
static const uint8_t HID_REPORT_MAP[] = {
    0x05, 0x0C,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x01,        //   Report ID (1)
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xFF, 0x03,  //   Logical Maximum (0x3FF)
    0x19, 0x00,        //   Usage Minimum (0)
    0x2A, 0xFF, 0x03,  //   Usage Maximum (0x3FF)
    0x75, 0x10,        //   Report Size (16)
    0x95, 0x01,        //   Report Count (1)
    0x81, 0x00,        //   Input (Data, Array, Absolute)
    0xC0               // End Collection
};

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
enum Face { FACE_AUDIO = 0, FACE_BRIGHTNESS = 1, FACE_CLOCK = 2, FACE_COUNT = 3 };

// Screen brightness in percent (5..100), stored in flash.
static Preferences prefs;
static int brightnessPct = 80;
static void applyBrightness();
static Face face = FACE_AUDIO;
static int pressedButton = -1;      // button under the finger
static int litButton = -1;          // button flashing after a send
static uint32_t litUntilMs = 0;

static NimBLEServer* server = nullptr;
static NimBLEHIDDevice* hid = nullptr;
static NimBLECharacteristic* mediaInput = nullptr;
static NimBLECharacteristic* localCtsChr = nullptr;
static NimBLERemoteCharacteristic* remoteCtsChr = nullptr;

static volatile bool bleConnected = false;
static volatile bool bleSecure = false;
static volatile uint16_t bleConnHandle = BLE_HS_CONN_HANDLE_NONE;
static volatile uint32_t timeSyncDueMs = 0;
static volatile bool timeSyncPending = false;

static bool timeValid = false;
static uint32_t lastTimeSyncMs = 0;
static const char* timeSource = "";

// "Now playing" text, written by BLE callbacks, read by the drawing code.
static portMUX_TYPE trackMux = portMUX_INITIALIZER_UNLOCKED;
static char trackTitle[96] = "";
static char trackArtist[64] = "";
static char trackLine[168] = "";      // what the clock face scrolls
static volatile bool trackChanged = false;
static uint32_t trackShownAt = 0;     // start of the current scroll run

// Apple Media Service (iPhone): delivers title/artist of the playing song.
static const char* AMS_SERVICE = "89D3502B-0F36-433A-8EF4-C502AD55F8DC";
static const char* AMS_ENTITY_UPDATE = "2F7CABCE-808D-411F-9A0C-BB92BA96C102";

// Own "Now Playing" service, for Android or any app: write UTF-8 text.
static const char* NOWPLAYING_SERVICE = "7F1E0001-5A7C-4B8E-9F3D-2C6A1B0E4D10";
static const char* NOWPLAYING_TITLE = "7F1E0002-5A7C-4B8E-9F3D-2C6A1B0E4D10";

static const char* flashText = nullptr;
static uint32_t flashUntilMs = 0;

static void flash(const char* text, uint32_t ms = 1000) {
  flashText = text;
  flashUntilMs = millis() + ms;
}

// ---------------------------------------------------------------------------
// Time. The Current Time characteristic (0x2A2B) holds local wall-clock
// time, so the system clock runs in "UTC" = phone's local time.
// ---------------------------------------------------------------------------
static bool applyCurrentTime(const uint8_t* d, size_t len, const char* source) {
  if (len < 7) return false;
  int year = d[0] | (d[1] << 8);
  if (year < 2000 || d[2] < 1 || d[2] > 12 || d[3] < 1 || d[3] > 31 ||
      d[4] > 23 || d[5] > 59 || d[6] > 59)
    return false;

  struct tm t = {};
  t.tm_year = year - 1900;
  t.tm_mon = d[2] - 1;
  t.tm_mday = d[3];
  t.tm_hour = d[4];
  t.tm_min = d[5];
  t.tm_sec = d[6];
  struct timeval tv;
  tv.tv_sec = mktime(&t);
  tv.tv_usec = (len >= 9) ? (long)d[8] * 1000000L / 256 : 0;
  settimeofday(&tv, nullptr);
  if (strcmp(source, "RTC") != 0) rtcSave(t);

  timeValid = true;
  lastTimeSyncMs = millis();
  timeSource = source;
  Serial.printf("Time set from %s: %04d-%02d-%02d %02d:%02d:%02d\n", source,
                year, d[2], d[3], d[4], d[5], d[6]);
  if (localCtsChr) localCtsChr->setValue(d, len < 10 ? len : 10);
  return true;
}

static void onRemoteTimeNotify(NimBLERemoteCharacteristic*, uint8_t* data,
                               size_t len, bool) {
  applyCurrentTime(data, len, "phone");
}

// Copy UTF-8 text into an ASCII buffer the display fonts can show.
// Common accented letters become their plain form (ä -> ae, é -> e ...).
static void toDisplayText(const uint8_t* in, size_t len, char* out, size_t outSize) {
  size_t o = 0;
  auto put = [&](const char* t) {
    while (*t && o + 1 < outSize) out[o++] = *t++;
  };
  for (size_t i = 0; i < len && in[i];) {
    uint32_t c = in[i];
    int n = 1;
    if (c >= 0xF0 && i + 3 < len) { c = ((c & 7) << 18) | ((in[i + 1] & 63) << 12) | ((in[i + 2] & 63) << 6) | (in[i + 3] & 63); n = 4; }
    else if (c >= 0xE0 && i + 2 < len) { c = ((c & 15) << 12) | ((in[i + 1] & 63) << 6) | (in[i + 2] & 63); n = 3; }
    else if (c >= 0xC0 && i + 1 < len) { c = ((c & 31) << 6) | (in[i + 1] & 63); n = 2; }
    i += n;

    if (c >= 0x20 && c < 0x7F) { char b[2] = {(char)c, 0}; put(b); continue; }
    switch (c) {
      case 0xE4: put("ae"); continue;  case 0xC4: put("Ae"); continue;
      case 0xF6: put("oe"); continue;  case 0xD6: put("Oe"); continue;
      case 0xFC: put("ue"); continue;  case 0xDC: put("Ue"); continue;
      case 0xDF: put("ss"); continue;
      case 0x2018: case 0x2019: put("'"); continue;
      case 0x201C: case 0x201D: put("\""); continue;
      case 0x2013: case 0x2014: put("-"); continue;
      case 0x2026: put("..."); continue;
      case '\n': case '\t': put(" "); continue;
    }
    if (c >= 0xC0 && c <= 0xFF) {  // other Latin-1 letters -> base letter
      static const char base[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
      char b[2] = {base[c - 0xC0], 0};
      put(b);
    }
    // anything else (emoji, CJK ...) is skipped
  }
  out[o] = 0;
}

static void setTrack(const char* title, const char* artist) {
  taskENTER_CRITICAL(&trackMux);
  if (title) strlcpy(trackTitle, title, sizeof(trackTitle));
  if (artist) strlcpy(trackArtist, artist, sizeof(trackArtist));
  if (trackTitle[0] && trackArtist[0])
    snprintf(trackLine, sizeof(trackLine), "%s  -  %s", trackTitle, trackArtist);
  else
    snprintf(trackLine, sizeof(trackLine), "%s", trackTitle[0] ? trackTitle : trackArtist);
  trackChanged = true;
  taskEXIT_CRITICAL(&trackMux);
}

// AMS notification: [EntityID, AttributeID, Flags, UTF-8 value...]
static void onAmsEntityUpdate(NimBLERemoteCharacteristic*, uint8_t* d, size_t len, bool) {
  if (len < 3 || d[0] != 2) return;  // 2 = Track entity
  char text[96];
  toDisplayText(d + 3, len - 3, text, sizeof(text));
  if (d[1] == 0) setTrack(nullptr, text);       // 0 = Artist
  else if (d[1] == 2) setTrack(text, nullptr);  // 2 = Title
}

// Android / app: plain UTF-8 text, e.g. "Song - Artist".
class NowPlayingCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo&) override {
    NimBLEAttValue v = c->getValue();
    char text[96];
    toDisplayText(v.data(), v.size(), text, sizeof(text));
    taskENTER_CRITICAL(&trackMux);
    trackArtist[0] = 0;
    taskEXIT_CRITICAL(&trackMux);
    setTrack(text, nullptr);
  }
};

static bool phoneServicesDone = false;

// Runs once per connection, in loop(): find the phone's time and media services.
static void discoverPhoneServices() {
  phoneServicesDone = true;
  NimBLEClient* client = server->getClient(bleConnHandle);
  if (!client) return;

  NimBLERemoteService* cts = client->getService(NimBLEUUID((uint16_t)0x1805));
  if (cts) {
    remoteCtsChr = cts->getCharacteristic(NimBLEUUID((uint16_t)0x2A2B));
    if (remoteCtsChr && remoteCtsChr->canNotify())
      remoteCtsChr->subscribe(true, onRemoteTimeNotify);
  } else {
    Serial.println("Phone has no Current Time Service (normal for Android).");
    if (!timeValid) flash("Phone sends no time", 1800);
  }

  NimBLERemoteService* ams = client->getService(NimBLEUUID(AMS_SERVICE));
  if (ams) {
    NimBLERemoteCharacteristic* upd = ams->getCharacteristic(NimBLEUUID(AMS_ENTITY_UPDATE));
    if (upd && upd->subscribe(true, onAmsEntityUpdate)) {
      const uint8_t track[] = {2, 0, 2};  // Track entity: Artist, Title
      upd->writeValue(track, sizeof(track), true);
      Serial.println("Apple Media Service: subscribed to song title");
    }
  } else {
    Serial.println("Phone has no Apple Media Service (normal for Android).");
  }
}

// Runs in loop(): GATT client calls block, so never call them from callbacks.
static void syncTimeFromPhone() {
  if (!bleConnected || !server) return;
  if (!phoneServicesDone) discoverPhoneServices();
  if (!remoteCtsChr) return;
  if (remoteCtsChr->canRead()) {
    NimBLEAttValue v = remoteCtsChr->readValue();
    if (applyCurrentTime(v.data(), v.size(), "phone")) flash("Time synced");
  }
}

// ---------------------------------------------------------------------------
// BLE
// ---------------------------------------------------------------------------
class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo& info) override {
    bleConnected = true;
    bleSecure = false;
    bleConnHandle = info.getConnHandle();
    remoteCtsChr = nullptr;
    phoneServicesDone = false;
    Serial.printf("Connected: %s\n", info.getAddress().toString().c_str());
    NimBLEDevice::startSecurity(info.getConnHandle());
  }

  void onDisconnect(NimBLEServer*, NimBLEConnInfo&, int reason) override {
    bleConnected = false;
    bleSecure = false;
    bleConnHandle = BLE_HS_CONN_HANDLE_NONE;
    remoteCtsChr = nullptr;
    timeSyncPending = false;
    phoneServicesDone = false;
    setTrack("", "");
    Serial.printf("Disconnected (reason %d), advertising again\n", reason);
  }

  void onAuthenticationComplete(NimBLEConnInfo& info) override {
    bleSecure = info.isEncrypted();
    Serial.printf("Pairing %s (bonded=%d)\n", bleSecure ? "OK" : "FAILED",
                  info.isBonded());
    if (bleSecure) {
      timeSyncDueMs = millis() + 1500;
      timeSyncPending = true;
    }
  }
};

// Lets an app (e.g. on Android) write the time to us.
class LocalTimeCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo&) override {
    NimBLEAttValue v = c->getValue();
    applyCurrentTime(v.data(), v.size(), "app");
  }
};

static void setupBle() {
  NimBLEDevice::init(BT_DEVICE_NAME);
  NimBLEDevice::setPower(9);
  NimBLEDevice::setSecurityAuth(true, false, true);  // bond, Just Works, SC
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);

  server = NimBLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());
  server->advertiseOnDisconnect(true);

  hid = new NimBLEHIDDevice(server);
  hid->setManufacturer("LiveImager");
  hid->setPnp(0x02, 0xE502, 0xA111, 0x0210);
  hid->setHidInfo(0x00, 0x01);
  hid->setReportMap((uint8_t*)HID_REPORT_MAP, sizeof(HID_REPORT_MAP));
  mediaInput = hid->getInputReport(1);
  hid->setBatteryLevel(batteryPercent >= 0 ? batteryPercent : 100);

  NimBLEService* cts = server->createService(NimBLEUUID((uint16_t)0x1805));
  localCtsChr = cts->createCharacteristic(
      NimBLEUUID((uint16_t)0x2A2B),
      NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_ENC);
  localCtsChr->setCallbacks(new LocalTimeCallbacks());

  NimBLEService* np = server->createService(NimBLEUUID(NOWPLAYING_SERVICE));
  NimBLECharacteristic* npTitle = np->createCharacteristic(
      NimBLEUUID(NOWPLAYING_TITLE), NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  npTitle->setCallbacks(new NowPlayingCallbacks());

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->setName(BT_DEVICE_NAME);
  adv->setAppearance(HID_KEYBOARD);
  adv->addServiceUUID(hid->getHidService()->getUUID());
  // Scan response: ask iPhones to offer the Apple Media Service
  // (service solicitation, AD type 0x15, 128-bit UUID little-endian).
  {
    NimBLEUUID ams(AMS_SERVICE);
    const uint8_t* u = ams.getValue();
    uint8_t ad[18] = {17, 0x15};
    memcpy(ad + 2, u, 16);
    NimBLEAdvertisementData sr;
    sr.addData(ad, sizeof(ad));
    adv->enableScanResponse(true);
    adv->setScanResponseData(sr);
  }
  adv->start();
  Serial.println("Advertising as \"" BT_DEVICE_NAME "\"");
}

static void sendMediaKey(uint16_t usage) {
  if (!bleConnected || !mediaInput) return;
  uint8_t report[2] = {(uint8_t)(usage & 0xFF), (uint8_t)(usage >> 8)};
  mediaInput->setValue(report, sizeof(report));
  mediaInput->notify();
  delay(15);
  uint8_t release[2] = {0, 0};
  mediaInput->setValue(release, sizeof(release));
  mediaInput->notify();
}

// ---------------------------------------------------------------------------
// Drawing helpers (everything is drawn into the frame buffer "cv")
// ---------------------------------------------------------------------------
static void drawBtRune(int x, int y, int h, int col, int thick) {
  int w = h / 2;
  int top = y - h / 2, bot = y + h / 2;
  for (int o = 0; o < thick; o++) {
    cv.drawLine(x + o, top, x + o, bot, col);
    cv.drawLine(x + o, top, x + w / 2 + o + w / 4, top + h / 4, col);
    cv.drawLine(x + w / 2 + o + w / 4, top + h / 4, x - w / 2 + o, y + h / 4, col);
    cv.drawLine(x + o, bot, x + w / 2 + o + w / 4, bot - h / 4, col);
    cv.drawLine(x + w / 2 + o + w / 4, bot - h / 4, x - w / 2 + o, y - h / 4, col);
  }
}

static int P(float v, float s) { return (int)lroundf(v * s); }

// Icon artwork is designed for a 240 px screen; s scales it.
static void drawIcon(Icon ic, int x, int y, int col) {
  float s;
  switch (ic) {
    case IC_PLAY:  // play triangle + pause bars
      s = 2.6f;
      cv.fillTriangle(x + P(-16, s), y + P(-13, s), x + P(-16, s), y + P(13, s), x + P(2, s), y, col);
      cv.fillRect(x + P(6, s), y + P(-12, s), P(5, s), P(24, s), col);
      cv.fillRect(x + P(14, s), y + P(-12, s), P(5, s), P(24, s), col);
      break;
    case IC_PREV:
      s = 2.7f;
      cv.fillRect(x + P(-11, s), y + P(-9, s), P(3, s), P(18, s), col);
      cv.fillTriangle(x + P(-8, s), y, x + P(1, s), y + P(-9, s), x + P(1, s), y + P(9, s), col);
      cv.fillTriangle(x + P(1, s), y, x + P(10, s), y + P(-9, s), x + P(10, s), y + P(9, s), col);
      break;
    case IC_NEXT:
      s = 2.7f;
      cv.fillTriangle(x + P(-10, s), y + P(-9, s), x + P(-10, s), y + P(9, s), x + P(-1, s), y, col);
      cv.fillTriangle(x + P(-1, s), y + P(-9, s), x + P(-1, s), y + P(9, s), x + P(8, s), y, col);
      cv.fillRect(x + P(8, s), y + P(-9, s), P(3, s), P(18, s), col);
      break;
    case IC_VOLUP:
    case IC_VOLDN: {
      s = 2.0f;
      int sx = x + P(-2, s);
      cv.fillRect(sx + P(-10, s), y + P(-4, s), P(6, s), P(8, s), col);
      cv.fillTriangle(sx + P(-5, s), y, sx + P(3, s), y + P(-9, s), sx + P(3, s), y + P(9, s), col);
      cv.fillRect(x + P(6, s), y + P(-1, s), P(10, s), P(3, s), col);
      if (ic == IC_VOLUP) cv.fillRect(x + P(10, s), y + P(-5, s), P(3, s), P(11, s), col);
      break;
    }
    case IC_MUTE:
      s = 2.0f;
      cv.fillRect(x + P(-8, s), y + P(-3, s), P(4, s), P(6, s), col);
      cv.fillTriangle(x + P(-5, s), y, x + P(1, s), y + P(-7, s), x + P(1, s), y + P(7, s), col);
      for (int o = 0; o < 3; o++) {
        cv.drawLine(x + P(3, s) + o, y + P(-4, s), x + P(9, s) + o, y + P(4, s), col);
        cv.drawLine(x + P(3, s) + o, y + P(4, s), x + P(9, s) + o, y + P(-4, s), col);
      }
      break;
  }
}

// Media and clock pages use amber, the brightness page blue.
static int pageAccent() { return face == FACE_BRIGHTNESS ? C_ACCENT : C_AMBER; }

// iPhone's default text size is 17 pt (about 2.6 mm tall). On this 314 ppi
// screen that is about 33 px, closest to FreeSans 18pt (35 px).
static const lgfx::IFont* const FONT_BODY = &lgfx::fonts::FreeSans18pt7b;

static void drawFaceDots() {
  for (int i = 0; i < FACE_COUNT; i++) {
    int x = CX - 28 + i * 28, y = 452;
    if (i == face) cv.fillCircle(x, y, 8, pageAccent());
    else cv.drawCircle(x, y, 8, C_DIM);
  }
}

// Battery symbol + percent at the top edge (only with a battery fitted).
static void drawBattery() {
  if (batteryPercent < 0) return;
  char txt[8];
  snprintf(txt, sizeof(txt), "%d%%", batteryPercent);
  bool body = (face == FACE_AUDIO);  // page 1: iPhone body text size
  cv.setFont(body ? FONT_BODY : &lgfx::fonts::FreeSansBold9pt7b);
  int tw = cv.textWidth(txt);
  int bw = body ? 44 : 30, bh = body ? 22 : 15, gap = 8;
  int x = CX - (bw + 3 + gap + tw) / 2, y = body ? 30 : 22;
  int col = batteryCharging ? pageAccent() : (batteryPercent <= 20 ? C_WARN : C_PLAY);
  cv.drawRoundRect(x, y - bh / 2, bw, bh, 3, C_DIM);
  cv.fillRect(x + bw, y - 3, 3, 6, C_DIM);
  int fw = (bw - 4) * batteryPercent / 100;
  if (fw > 0) cv.fillRect(x + 2, y - bh / 2 + 2, fw, bh - 4, col);
  cv.setTextColor(batteryCharging ? pageAccent() : C_DIM);
  cv.setTextDatum(lgfx::textdatum::middle_left);
  cv.drawString(txt, x + bw + 3 + gap, y);
}

static void drawFlash() {
  if (!flashText || millis() > flashUntilMs) return;
  cv.setFont(FONT_BODY);
  cv.setTextSize(1);
  int w = cv.textWidth(flashText) + 48;
  cv.fillRoundRect(CX - w / 2, CY - 32, w, 64, 32, C_FLASH_BG);
  cv.drawRoundRect(CX - w / 2, CY - 32, w, 64, 32, pageAccent());
  cv.setTextColor(C_TEXT);
  cv.setTextDatum(lgfx::textdatum::middle_center);
  cv.drawString(flashText, CX, CY);
}

// ---------------------------------------------------------------------------
// Faces
// ---------------------------------------------------------------------------
static void drawPairingScreen() {
  float pulse = 0.5f + 0.5f * sinf(millis() / 300.0f);
  uint8_t b = 60 + (uint8_t)(150 * pulse);
  // pulsing amber ring (0xFFC107 scaled by b)
  setPaletteEntry(C_PULSE, ((uint32_t)b << 16) | ((uint32_t)(b * 193 / 255) << 8) | (b * 7 / 255));
  cv.fillArc(CX, CY, 239, 226, 0, 360, C_PULSE);

  cv.fillCircle(CX, 184, 64, C_AMBER_BG);
  drawBtRune(CX - 2, 184, 68, C_AMBER, 4);

  cv.setTextDatum(lgfx::textdatum::middle_center);
  cv.setTextSize(1);
  cv.setFont(FONT_BODY);
  cv.setTextColor(C_TEXT);
  cv.drawString("Ready to pair", CX, 290);
  cv.setTextColor(C_DIM);
  cv.drawString("Phone > Bluetooth >", CX, 336);
  cv.setTextColor(C_AMBER);
  cv.drawString(BT_DEVICE_NAME, CX, 382);
  drawBattery();
  drawFaceDots();
}

static void drawAudioFace() {
  if (!bleConnected) {
    drawPairingScreen();
    return;
  }
  bool lit = millis() < litUntilMs;
  for (int i = 0; i < BUTTON_COUNT; i++) {
    const MediaButton& b = BUTTONS[i];
    bool hi = (i == pressedButton) || (lit && i == litButton);
    int fill = hi ? C_AMBER : (b.icon == IC_PLAY ? C_PLAY_BG : C_BTN);
    int side = b.r * 2, rad = b.r / 4;
    cv.fillRoundRect(b.x - b.r, b.y - b.r, side, side, rad, fill);
    if (b.icon == IC_PLAY && !hi) {
      cv.drawRoundRect(b.x - b.r, b.y - b.r, side, side, rad, C_PLAY);
      cv.drawRoundRect(b.x - b.r + 1, b.y - b.r + 1, side - 2, side - 2, rad, C_PLAY);
    }
    drawIcon(b.icon, b.x, b.y, hi ? C_BG : (b.icon == IC_PLAY ? C_PLAY : C_TEXT));
  }

  // connection indicator
  cv.fillCircle(60, 420, 24, C_BTN);
  drawBtRune(58, 420, 26, bleSecure ? C_AMBER : C_WARN, 3);
  drawBattery();
  drawFaceDots();
}

// ---- Clock page, styled like the iOS Lock Screen (amber) -------------------
// Date line, very large time, and a "Now Playing" card with the song.
static constexpr int CARD_X = 24, CARD_Y = 262, CARD_W = 432, CARD_H = 150;
static constexpr int TITLE_X = 48, TITLE_W = 384;
static constexpr int TICKER_SPEED = 50;  // pixels per second

static void drawNowPlayingCard() {
  char title[sizeof(trackTitle)], artist[sizeof(trackArtist)], line[sizeof(trackLine)];
  taskENTER_CRITICAL(&trackMux);
  memcpy(title, trackTitle, sizeof(title));
  memcpy(artist, trackArtist, sizeof(artist));
  memcpy(line, trackLine, sizeof(line));
  bool changed = trackChanged;
  trackChanged = false;
  taskEXIT_CRITICAL(&trackMux);
  if (changed) trackShownAt = millis();
  // Text from an app arrives as one line in "title".
  if (!title[0] && line[0]) strlcpy(title, line, sizeof(title));

  cv.fillRoundRect(CARD_X, CARD_Y, CARD_W, CARD_H, 28, C_AMBER_BG);

  cv.setTextSize(1);
  cv.setTextDatum(lgfx::textdatum::middle_left);
  cv.setFont(&lgfx::fonts::FreeSansBold9pt7b);
  cv.setTextColor(C_AMBER);
  cv.drawString("NOW PLAYING", TITLE_X, CARD_Y + 30);

  // Title: scrolls right-to-left when it is too long for the card.
  cv.setFont(&lgfx::fonts::FreeSansBold18pt7b);
  cv.setTextColor(title[0] ? C_TEXT : C_DIM);
  const char* shown = title[0] ? title : "Not playing";
  int tw = cv.textWidth(shown);
  int ty = CARD_Y + 74;
  cv.setClipRect(TITLE_X, ty - 24, TITLE_W, 48);
  if (tw <= TITLE_W) {
    cv.drawString(shown, TITLE_X, ty);
  } else {
    uint32_t travel = tw + TITLE_W;
    uint32_t off = ((millis() - trackShownAt) * TICKER_SPEED / 1000) % travel;
    cv.drawString(shown, TITLE_X + TITLE_W - (int)off, ty);
  }
  cv.clearClipRect();

  if (artist[0]) {
    cv.setFont(&lgfx::fonts::FreeSans12pt7b);
    cv.setTextColor(C_AMBER);
    cv.setClipRect(TITLE_X, CARD_Y + 100, TITLE_W, 40);
    cv.drawString(artist, TITLE_X, CARD_Y + 118);
    cv.clearClipRect();
  }
}

static void drawClockFace() {
  drawBattery();
  cv.setTextSize(1);
  cv.setTextDatum(lgfx::textdatum::middle_center);

  char buf[40];
  struct tm t = {};
  if (timeValid) {
    time_t now = time(nullptr);
    gmtime_r(&now, &t);
  }

  // Date line (iOS: "Thursday, 17 December")
  cv.setFont(&lgfx::fonts::FreeSansBold18pt7b);
  if (timeValid) {
    strftime(buf, sizeof(buf), "%A, %d %B", &t);
    if (cv.textWidth(buf) > 430) strftime(buf, sizeof(buf), "%a, %d %b", &t);
    cv.setTextColor(C_AMBER);
  } else {
    strlcpy(buf, bleConnected ? "Waiting for time" : "Connect phone", sizeof(buf));
    cv.setTextColor(C_DIM);
  }
  cv.drawString(buf, CX, 66);

  // Very large time
  cv.setFont(&ClockDigits);
  cv.setTextDatum(lgfx::textdatum::baseline_center);
  if (timeValid) {
    strftime(buf, sizeof(buf), "%H:%M", &t);
    cv.setTextColor(C_AMBER);
  } else {
    strlcpy(buf, "00:00", sizeof(buf));
    cv.setTextColor(C_GHOST);
  }
  cv.drawString(buf, CX, 236);

  drawNowPlayingCard();
  drawFaceDots();
}

// Brightness face: big percent, slider, and - / + buttons.
static constexpr int SLIDER_X = 60, SLIDER_W = 360, SLIDER_Y = 290, SLIDER_H = 28;
static constexpr int BR_BTN_Y = 390, BR_BTN_R = 46;  // - at x=110, + at x=370
static constexpr int BR_MINUS_X = 110, BR_PLUS_X = 370;
enum { BR_NONE, BR_MINUS, BR_PLUS, BR_SLIDER };
static int brPressed = BR_NONE;

static void drawSun(int x, int y, int r, int col) {
  cv.fillCircle(x, y, r, col);
  for (int i = 0; i < 8; i++) {
    float a = i * 45 * DEG_TO_RAD;
    cv.fillCircle(x + cosf(a) * (r + 14), y + sinf(a) * (r + 14), 4, col);
  }
}

static void drawBrightnessFace() {
  drawBattery();
  cv.setTextDatum(lgfx::textdatum::middle_center);
  cv.setTextSize(1);
  drawSun(CX, 90, 18, C_AMBER);

  cv.setFont(&lgfx::fonts::FreeSansBold18pt7b);
  cv.setTextColor(C_DIM);
  cv.drawString("Brightness", CX, 152);

  char buf[8];
  snprintf(buf, sizeof(buf), "%d%%", brightnessPct);
  cv.setFont(&lgfx::fonts::FreeSansBold24pt7b);
  cv.setTextSize(1.5f);
  cv.setTextColor(C_TEXT);
  cv.drawString(buf, CX, 222);
  cv.setTextSize(1);

  // slider
  int fillW = SLIDER_W * brightnessPct / 100;
  cv.fillRoundRect(SLIDER_X, SLIDER_Y - SLIDER_H / 2, SLIDER_W, SLIDER_H, SLIDER_H / 2, C_BTN);
  cv.fillRoundRect(SLIDER_X, SLIDER_Y - SLIDER_H / 2, max(fillW, SLIDER_H), SLIDER_H,
                   SLIDER_H / 2, C_ACCENT);
  cv.fillCircle(SLIDER_X + fillW, SLIDER_Y, brPressed == BR_SLIDER ? 26 : 22, C_TEXT);

  // - and + buttons
  const int xs[2] = {BR_MINUS_X, BR_PLUS_X};
  for (int i = 0; i < 2; i++) {
    bool hi = brPressed == (i == 0 ? BR_MINUS : BR_PLUS);
    int x = xs[i];
    cv.fillRoundRect(x - BR_BTN_R, BR_BTN_Y - BR_BTN_R, BR_BTN_R * 2, BR_BTN_R * 2, 14,
                     hi ? C_ACCENT : C_BTN);
    cv.fillRect(x - 20, BR_BTN_Y - 3, 40, 7, C_TEXT);
    if (i == 1) cv.fillRect(x - 3, BR_BTN_Y - 20, 7, 40, C_TEXT);
  }
  drawFaceDots();
}

static void render() {
  cv.fillScreen(C_BG);
  if (face == FACE_AUDIO) drawAudioFace();
  else if (face == FACE_CLOCK) drawClockFace();
  else drawBrightnessFace();
  drawFlash();
  pushFrame();
}

// ---------------------------------------------------------------------------
// Input: touch (tap / hold / swipe), side buttons, PWR key
// ---------------------------------------------------------------------------
static uint32_t lastActivityMs = 0;

// Swipe left = next face, swipe right = previous face (Audio, Clock, Brightness).
static void switchFace(int dir) {
  face = (Face)(((int)face + dir + FACE_COUNT) % FACE_COUNT);
}

static int hitButton(int x, int y) {
  for (int i = 0; i < BUTTON_COUNT; i++) {
    int r = BUTTONS[i].r + 10;  // a bit of slack for fingers
    if (abs(x - BUTTONS[i].x) <= r && abs(y - BUTTONS[i].y) <= r) return i;
  }
  return -1;
}

static void applyBrightness() {
  brightnessPct = constrain(brightnessPct, 5, 100);
  lcd.setBrightness((uint8_t)(brightnessPct * 255 / 100));
}

static void saveBrightness() {
  prefs.putUChar("bright", (uint8_t)brightnessPct);
}

static int hitBrightness(int x, int y) {
  if (abs(y - SLIDER_Y) <= 40 && x >= SLIDER_X - 30 && x <= SLIDER_X + SLIDER_W + 30)
    return BR_SLIDER;
  if (abs(y - BR_BTN_Y) <= BR_BTN_R + 10) {
    if (abs(x - BR_MINUS_X) <= BR_BTN_R + 10) return BR_MINUS;
    if (abs(x - BR_PLUS_X) <= BR_BTN_R + 10) return BR_PLUS;
  }
  return BR_NONE;
}

static void sliderTo(int x) {
  int pct = (x - SLIDER_X) * 100 / SLIDER_W;
  pct = constrain(pct, 5, 100);
  if (pct != brightnessPct) {
    brightnessPct = pct;
    applyBrightness();
  }
}

static void pressButtonVisual(int index, uint32_t ms) {
  litButton = index;
  litUntilMs = millis() + ms;
}

// Circle gesture: the finger's direction of travel is sampled every
// CIRCLE_STEP pixels and the change of direction is added up. One full
// circle turns the direction by 2*pi (positive = clockwise on the screen,
// because y points down).
static constexpr int CIRCLE_STEP = 12;
static constexpr float CIRCLE_TURN = 5.0f;  // about 290 degrees is enough
static constexpr int CIRCLE_MIN_PATH = 250;

static void handleTouch() {
  static bool down = false;
  static int sx, sy, lx, ly;
  static int px, py;            // last circle sample point
  static float heading, turn;   // circle tracking
  static bool hasHeading;
  static int pathLen;
  static uint32_t downAt = 0, lastRepeat = 0, lastSeen = 0;
  static bool held = false;

  int x, y;
  uint32_t now = millis();
  bool touching = readTouch(x, y);
  if (touching) lastSeen = now;
  // Ignore single missed reads while the finger is still down.
  if (!touching && down && now - lastSeen < 60) return;

  if (touching) {
    lastActivityMs = now;
    if (!down) {
      down = true;
      held = false;
      sx = lx = x;
      sy = ly = y;
      px = x;
      py = y;
      hasHeading = false;
      turn = 0;
      pathLen = 0;
      downAt = now;
      pressedButton = (face == FACE_AUDIO && bleConnected) ? hitButton(x, y) : -1;
      brPressed = (face == FACE_BRIGHTNESS) ? hitBrightness(x, y) : BR_NONE;
      if (brPressed == BR_SLIDER) sliderTo(x);
    } else {
      lx = x;
      ly = y;
      int mx = x - px, my = y - py;
      if (mx * mx + my * my >= CIRCLE_STEP * CIRCLE_STEP) {
        float h = atan2f((float)my, (float)mx);
        if (hasHeading) {
          float d = h - heading;
          while (d > PI) d -= 2 * PI;
          while (d < -PI) d += 2 * PI;
          turn += d;
        }
        heading = h;
        hasHeading = true;
        pathLen += (int)sqrtf((float)(mx * mx + my * my));
        px = x;
        py = y;
      }
      if (abs(lx - sx) > 50 || abs(ly - sy) > 50) {  // swiping
        pressedButton = -1;
        if (brPressed != BR_SLIDER) brPressed = BR_NONE;
      }
      if (brPressed == BR_SLIDER) sliderTo(x);
    }

    // hold: repeat volume, or re-sync time on the clock face
    if (now - downAt > 500) {
      if (pressedButton >= 0 && BUTTONS[pressedButton].repeat && now - lastRepeat > 150) {
        lastRepeat = now;
        held = true;
        sendMediaKey(BUTTONS[pressedButton].usage);
      }
      if (face == FACE_CLOCK && !held && abs(lx - sx) < 30 && abs(ly - sy) < 30 &&
          pathLen < 40 && now - downAt > 800) {
        held = true;
        if (bleConnected && bleSecure) {
          timeSyncDueMs = now;
          timeSyncPending = true;
          flash("Syncing...");
        } else {
          flash("Not connected");
        }
      }
    }
    return;
  }

  if (!down) return;
  down = false;
  int dx = lx - sx, dy = ly - sy;

  bool circle = face == FACE_CLOCK && !held && pathLen > CIRCLE_MIN_PATH &&
                fabsf(turn) > CIRCLE_TURN;

  if (circle) {
    // Clock page: clockwise circle = next page, counter-clockwise = previous.
    switchFace(turn > 0 ? 1 : -1);
  } else if (face == FACE_CLOCK && abs(dx) > 100 && abs(dx) > abs(dy)) {
    // Clock page: swipe left = next song, swipe right = previous song.
    if (bleConnected) {
      sendMediaKey(dx < 0 ? BUTTONS[BTN_NEXT_INDEX].usage : BUTTONS[BTN_PREV_INDEX].usage);
      flash(dx < 0 ? "Next song" : "Previous song", 900);
    } else {
      flash("Not connected");
    }
  } else if (brPressed == BR_SLIDER) {
    saveBrightness();  // finished dragging
  } else if (brPressed == BR_MINUS || brPressed == BR_PLUS) {
    brightnessPct += (brPressed == BR_PLUS) ? 10 : -10;
    applyBrightness();
    saveBrightness();
  } else if (abs(dx) > 100 && abs(dx) > abs(dy)) {
    switchFace(dx < 0 ? 1 : -1);
  } else if (abs(dy) > 100 && abs(dy) > abs(dx)) {
    // Swipe up = brighter, swipe down = darker (10 % per swipe).
    brightnessPct += (dy < 0) ? 10 : -10;
    applyBrightness();
    saveBrightness();
    static char msg[24];
    snprintf(msg, sizeof(msg), "Brightness %d%%", brightnessPct);
    flash(msg, 800);
  } else if (face == FACE_CLOCK && !held && abs(dx) < 30 && abs(dy) < 30 && pathLen < 60) {
    // Tap on the clock: back to the media page.
    face = FACE_AUDIO;
  } else if (pressedButton >= 0 && !held) {
    sendMediaKey(BUTTONS[pressedButton].usage);
    pressButtonVisual(pressedButton, 200);
  }
  pressedButton = -1;
  brPressed = BR_NONE;
}

// Side buttons: press = one step, hold = repeat.
struct SideButton {
  int pin;
  uint16_t usage;
  const char* name;
  bool down = false;
  uint32_t changedAt = 0, lastRepeat = 0;

  void begin() {
    if (pin >= 0) pinMode(pin, INPUT_PULLUP);
  }
  void poll() {
    if (pin < 0) return;
    uint32_t now = millis();
    bool d = digitalRead(pin) == LOW;
    if (d != down && now - changedAt > 25) {
      down = d;
      changedAt = now;
      lastActivityMs = now;
      if (d) fire();
    } else if (down && now - changedAt > 500 && now - lastRepeat > 150) {
      lastActivityMs = now;
      fire();
    }
  }
  void fire() {
    lastRepeat = millis();
    if (!bleConnected) {
      flash("Not connected");
      return;
    }
    sendMediaKey(usage);
    flash(name, 600);
  }
};

static SideButton btnPlus{PIN_BTN_PLUS, USAGE_VOLUP, "Volume +"};
static SideButton btnMinus{PIN_BTN_MINUS, USAGE_VOLDN, "Volume -"};

static void pollPowerKey() {
  static uint32_t last = 0;
  if (!pmuOk || millis() - last < 100) return;
  last = millis();
  pmu.getIrqStatus();
  if (pmu.isPekeyShortPressIrq()) {
    lastActivityMs = millis();
    if (bleConnected) {
      sendMediaKey(BUTTONS[BTN_PLAY_INDEX].usage);
      pressButtonVisual(BTN_PLAY_INDEX, 300);
      flash("Play / Pause", 700);
    } else {
      flash("Not connected");
    }
  }
  pmu.clearIrqStatus();
}

// Serial: "T YYYY-MM-DD HH:MM:SS"
static void handleSerial() {
  static char line[40];
  static uint8_t n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r' || c == '\n') {
      line[n] = 0;
      int Y, M, D, h, m, s;
      if (n && (line[0] == 'T' || line[0] == 't') &&
          sscanf(line + 1, " %d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &s) == 6) {
        uint8_t d[7] = {(uint8_t)(Y & 0xFF), (uint8_t)(Y >> 8), (uint8_t)M,
                        (uint8_t)D, (uint8_t)h, (uint8_t)m, (uint8_t)s};
        if (!applyCurrentTime(d, sizeof(d), "serial")) Serial.println("Invalid time");
      } else if (n) {
        Serial.println("Use: T YYYY-MM-DD HH:MM:SS");
      }
      n = 0;
    } else if (n < sizeof(line) - 1) {
      line[n++] = c;
    }
  }
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  setenv("TZ", "UTC0", 1);
  tzset();

  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, 400000);
  setupPower();  // also resets the display
  Wire.setClock(400000);
  setupTouch();
  readBattery();

  lcd.init();
  lcd.setRotation(0);
  prefs.begin("remote", false);
  brightnessPct = prefs.getUChar("bright", LCD_BRIGHTNESS * 100 / 255);
  applyBrightness();
  lcd.fillScreen(0);

  cv.setColorDepth(lgfx::palette_4bit);
  if (!cv.createSprite(W, H)) {
    Serial.println("Not enough memory for the frame buffer!");
  }
  for (int i = 0; i < 16; i++) setPaletteEntry(i, PALETTE[i]);

  // Time from the real-time clock, if it was set before.
  uint8_t d[7];
  if (rtcRead(d)) applyCurrentTime(d, sizeof(d), "RTC");

  btnPlus.begin();
  btnMinus.begin();

  setupBle();
  lastActivityMs = millis();
}

void loop() {
  handleTouch();
  btnPlus.poll();
  btnMinus.poll();
  pollPowerKey();
  handleSerial();

  if (timeSyncPending && (int32_t)(millis() - timeSyncDueMs) >= 0) {
    timeSyncPending = false;
    syncTimeFromPhone();
  }
  if (bleConnected && bleSecure && remoteCtsChr && !timeSyncPending &&
      millis() - lastTimeSyncMs > TIME_RESYNC_MS) {
    timeSyncDueMs = millis();
    timeSyncPending = true;
  }

  static uint32_t lastBattery = 0;
  if (millis() - lastBattery > 5000) {
    lastBattery = millis();
    int before = batteryPercent;
    readBattery();
    if (hid && batteryPercent >= 0 && batteryPercent != before)
      hid->setBatteryLevel(batteryPercent, bleConnected);
  }

  if (face != FACE_CLOCK && millis() - lastActivityMs > IDLE_TO_CLOCK_MS) {
    face = FACE_CLOCK;
  }

  static uint32_t lastDraw = 0;
  if (millis() - lastDraw >= 40) {
    lastDraw = millis();
    render();
  }
}
