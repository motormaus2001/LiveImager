/*
 * LiveImager Remote — Waveshare ESP32-C6-Touch-AMOLED-2.16
 * (480x480 AMOLED, touch, AXP2101 battery management, PCF85063 RTC)
 *
 *  - Advertises over Bluetooth LE so the phone can find it and pair.
 *  - Face 1 "Audio": touch buttons Play/Pause, Previous, Next, Volume +/-,
 *    Mute, sent to the phone as a BLE media remote (HID).
 *  - Face 3 "Clock" (iOS Lock Screen style, amber): the album cover of the
 *    song (from Apple's catalogue, needs Wi-Fi in config.h; the time when
 *    nothing plays) and a
 *    "Now Playing" card. Swipe left = next song, swipe right = previous
 *    song. Circle clockwise / counter-clockwise = next / previous page.
 *    Tap = back to the media page.
 *    Time comes from the phone and is kept in the battery-backed RTC.
 *  - Side buttons: +/KEY = Volume +, BOOT/- = Volume -, PWR = Play/Pause,
 *    hold PWR 2 s = switch off (short PWR press switches on again).
 *  - Swipe left/right to switch faces. After 10 s without activity the
 *    clock is shown.
 *
 *  The ESP32-C6 has Bluetooth LE only (no Classic Bluetooth / A2DP), so the
 *  remote controls the phone's player; it does not stream audio itself.
 *
 *  - Notifications from the iPhone (Apple Notification Center Service)
 *    are shown like on an Apple Watch; calls can be accepted or declined.
 *  - Double tap (not on a button): pause the music and start Siri.
 *  - Battery: 100-segment bar along the top edge, filled from the left
 *    (green / yellow / red), animated while charging. Symbol and percentage
 *    on the brightness page.
 *  - AMOLED care: every 10 min a short screen refresh and a 2-pixel shift.
 *  - Sleeps after 1 min without a Bluetooth connection, or after 10 min
 *    without a new song title (see config.h).
 *
 *  Song title: iPhone via Apple Media Service (automatic). Android/apps:
 *  write UTF-8 text to characteristic 7F1E0002-5A7C-4B8E-9F3D-2C6A1B0E4D10.
 *  Serial (115200): "T 2026-12-05 18:30:00" sets the clock by hand;
 *  "ssid <name>" and "pass <password>" set the Wi-Fi for album covers.
 *
 *  Libraries: NimBLE-Arduino (>= 2.1), LovyanGFX (>= 1.2), XPowersLib.
 *  Board: "ESP32C6 Dev Module", USB CDC On Boot: Enabled.
 */
#include <Arduino.h>
#include <Wire.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include <LovyanGFX.hpp>
#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>
#include <Preferences.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <math.h>
#include <sys/time.h>
#include <time.h>
#include "config.h"
#include "ui_types.h"
#include "clock_font.h"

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
  C_PLAY_BG, C_FLASH_BG, C_YELLOW, C_GHOST, C_PULSE, C_AMBER, C_AMBER_BG, C_APP
};
static uint32_t PALETTE[16] = {
    0x000000, 0x1A1F2B, 0x232A38, 0x3D7BFF, 0x2ECC71, 0xFFFFFF, 0x7A8394, 0xFF3B30,
    0x1E3B2C, 0x101828, 0xFFD60A, 0x30384A, 0x3D7BFF, GOLD_AMBER, 0x312306, 0x000000};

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
static constexpr int STRIP_ROWS = 8;  // small, to leave memory for Wi-Fi
static uint16_t stripBuf[W * STRIP_ROWS];

// AMOLED care: the whole picture is moved by a few pixels at every screen
// refresh (pixel shift), so fixed parts do not burn in. shiftX is even.
static int shiftX = 0, shiftY = 0;

// Album cover (clock page). The downloaded JPEG is drawn straight onto the
// panel (no picture buffer: memory is too tight), and pushFrame() then
// leaves that square alone until the cover is hidden again.
// The cover fills the whole screen below the battery bar.
static constexpr int COVER_TOP = 10;    // battery bar height
// The JPEG is kept in 4 KB pieces: memory is split up, so one large block
// is often not free.
static constexpr uint32_t ART_CHUNK = 4096;
static constexpr int ART_MAX_CHUNKS = 24;   // at most 96 KB
static uint8_t* artChunks[ART_MAX_CHUNKS];
static int artChunkCount = 0;
static uint32_t artJpgLen = 0;
static volatile bool artValid = false;  // artChunks hold the current song's cover
static bool artShow = false;            // set by render()
static bool artOnScreen = false;        // cover is on the panel; keep its area
static volatile int artSizeIdx = 0;     // first picture size to try (0 = largest)
static volatile bool artRetry = false;  // picture could not be shown: try smaller

static void freeCover() {
  for (int i = 0; i < artChunkCount; i++) free(artChunks[i]);
  artChunkCount = 0;
  artJpgLen = 0;
}

// Lets the JPEG decoder read the pieces as one file.
struct CoverData : public lgfx::DataWrapper {
  uint32_t pos = 0;
  int read(uint8_t* buf, uint32_t len) override {
    if (pos >= artJpgLen) return 0;
    if (len > artJpgLen - pos) len = artJpgLen - pos;
    uint32_t done = 0;
    while (done < len) {
      uint32_t c = pos / ART_CHUNK, o = pos % ART_CHUNK;
      uint32_t n = min(len - done, ART_CHUNK - o);
      memcpy(buf + done, artChunks[c] + o, n);
      done += n;
      pos += n;
    }
    return done;
  }
  void skip(int32_t offset) override { pos += offset; }
  bool seek(uint32_t offset) override {
    pos = offset;
    return true;
  }
  void close(void) override {}
  int32_t tell(void) override { return pos; }
};

static void pushFrame() {
  const uint8_t* fb = (const uint8_t*)cv.getBuffer();
  if (!fb) return;
  const uint16_t black = palette565[C_BG];
  // Area kept free for the cover (panel coordinates): all but the battery bar
  const int ax0 = 0, ay0 = COVER_TOP, aw = W, ah = H - COVER_TOP;
  lcd.startWrite();
  for (int y = 0; y < H; y += STRIP_ROWS) {
    uint16_t* dst = stripBuf;
    for (int r = 0; r < STRIP_ROWS; r++) {
      int sy = y + r - shiftY;
      if (sy < 0 || sy >= H) {
        for (int x = 0; x < W; x++) *dst++ = black;
        continue;
      }
      const uint8_t* src = fb + (size_t)sy * (W / 2);
      for (int x = 0; x < W; x += 2) {
        int sx = x - shiftX;
        if (sx < 0 || sx >= W) {
          *dst++ = black;
          *dst++ = black;
        } else {
          uint8_t two = src[sx / 2];
          *dst++ = palette565[two >> 4];    // first pixel: high nibble
          *dst++ = palette565[two & 0x0F];  // second pixel: low nibble
        }
      }
    }
    int oy0 = max(y, ay0), oy1 = min(y + STRIP_ROWS, ay0 + ah);
    if (!artOnScreen || oy0 >= oy1) {
      lcd.pushImage(0, y, W, STRIP_ROWS, (const lgfx::swap565_t*)stripBuf);
      continue;
    }
    // This strip crosses the cover: send everything around it.
    const int clip[4][4] = {{0, y, W, oy0 - y},
                            {0, oy0, ax0, oy1 - oy0},
                            {ax0 + aw, oy0, W - ax0 - aw, oy1 - oy0},
                            {0, oy1, W, y + STRIP_ROWS - oy1}};
    for (auto& c : clip) {
      if (c[2] <= 0 || c[3] <= 0) continue;
      lcd.setClipRect(c[0], c[1], c[2], c[3]);
      lcd.pushImage(0, y, W, STRIP_ROWS, (const lgfx::swap565_t*)stripBuf);
    }
    lcd.clearClipRect();
  }
  lcd.endWrite();
}

// Draw the cover JPEG onto the panel, scaled to fill the screen.
static bool drawCoverOnPanel() {
  CoverData data;
  lcd.startWrite();
  lcd.setClipRect(0, COVER_TOP, W, H - COVER_TOP);
  lcd.fillRect(0, COVER_TOP, W, H - COVER_TOP, 0);
  bool ok = lcd.drawJpg(&data, shiftX, shiftY, W, H, 0, 0, 0.0f, 0.0f);
  lcd.clearClipRect();
  lcd.endWrite();
  if (!ok) {
    Serial.printf("Cover: picture could not be shown (free memory %u, largest block %u)\n",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  }
  return ok;
}

// Every AMOLED_REFRESH_MS: black - white - black over the whole screen,
// then the picture comes back moved to the next pixel-shift position.
static void amoledRefresh() {
  static const int8_t ORBIT[][2] = {{0, 0}, {2, 0}, {2, 2}, {0, 2}, {-2, 2},
                                    {-2, 0}, {-2, -2}, {0, -2}, {2, -2}};
  static uint8_t step = 0;
  artOnScreen = false;  // drawn again after the refresh
  lcd.fillScreen(0x0000);
  delay(150);
  lcd.fillScreen(0xFFFF);
  delay(150);
  lcd.fillScreen(0x0000);
  delay(150);
  step = (step + 1) % (sizeof(ORBIT) / sizeof(ORBIT[0]));
  shiftX = ORBIT[step][0];
  shiftY = ORBIT[step][1];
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
  pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ | XPOWERS_AXP2101_PKEY_LONG_IRQ);
  pmu.setIrqLevelTime(XPOWERS_AXP2101_IRQ_TIME_2S);  // long press = 2 s
  // A short press of PWR switches the board on again after sleep.
  pmu.setPowerKeyPressOnTime(XPOWERS_POWERON_128MS);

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
static constexpr uint16_t USAGE_PAUSE = 0x00B1;
static constexpr uint16_t USAGE_SIRI = 0x00CF;  // Voice Command
static constexpr uint16_t USAGE_HOME = 0x0040;  // Menu = Home on iOS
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

// Apple Notification Center Service (ANCS): iPhone notifications.
static const char* ANCS_SERVICE = "7905F431-B5CE-4E99-A40F-4B1E122D00D0";
static const char* ANCS_NOTIF_SOURCE = "9FBF120D-6301-42D9-8C58-25E699A21DBD";
static const char* ANCS_CONTROL_POINT = "69D1D8F3-45E1-49A8-9821-9BBDFDAAD9D9";
static const char* ANCS_DATA_SOURCE = "22EAC6E9-24D6-4BB5-BE44-B36ACE7C7BFB";
// Android / apps: write "App\nTitle\nMessage" (UTF-8) to show a notification.
static const char* NOWPLAYING_NOTIFY = "7F1E0003-5A7C-4B8E-9F3D-2C6A1B0E4D10";

struct PhoneNotification {
  uint32_t uid;
  uint8_t category;  // ANCS category, 1 = incoming call
  char app[32];
  char title[64];
  char message[220];
};
static portMUX_TYPE notifMux = portMUX_INITIALIZER_UNLOCKED;
static PhoneNotification incoming;          // filled by the BLE task
static volatile bool incomingReady = false;
static volatile bool ancsRemoved = false;   // phone removed a notification
static volatile uint32_t ancsRemovedUid = 0;
static NimBLERemoteCharacteristic* ancsControl = nullptr;

// Notification on screen (Apple Watch style)
static PhoneNotification shown;
static bool notifVisible = false;
static uint32_t notifShownAt = 0;
static char notifLines[4][76];
static int notifLineCount = 0;
static char notifTitle[76];

static uint32_t lastActivityMs = 0;  // last touch or button press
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

static volatile uint32_t lastTitleChangeMs = 0;  // for the sleep timer

static void setTrack(const char* title, const char* artist) {
  if (title && title[0] && strcmp(title, trackTitle) != 0) lastTitleChangeMs = millis();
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

// ---------------------------------------------------------------------------
// Album cover: looked up in Apple's iTunes catalogue (the same covers as
// Apple Music) over Wi-Fi when the song changes. Wi-Fi is switched on only
// for the download.
// ---------------------------------------------------------------------------
static char artWant[168] = "";          // "title artist" to look up
static volatile bool artWantNew = false;
static bool coverEnabled = false;

// Wi-Fi name and password: set over USB serial ("ssid ...", "pass ...") and
// kept in flash; config.h gives the starting values.
static char wifiSsid[33] = WIFI_SSID;
static char wifiPass[65] = WIFI_PASSWORD;

// Wi-Fi stays connected (reconnects by itself) while the device is on.
static bool wifiUp() {
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(wifiSsid, wifiPass);
  for (int i = 0; i < 100 && WiFi.status() != WL_CONNECTED; i++) vTaskDelay(pdMS_TO_TICKS(100));
  if (WiFi.status() != WL_CONNECTED) {
    Serial.printf("Cover: Wi-Fi \"%s\" not connected (status %d)\n", wifiSsid, (int)WiFi.status());
    return false;
  }
  Serial.printf("Wi-Fi connected to \"%s\", IP %s\n", wifiSsid, WiFi.localIP().toString().c_str());
  return true;
}

static void wifiDown() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

static String urlEncode(const char* s) {
  String o;
  for (; *s; s++) {
    char c = *s;
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.') o += c;
    else if (c == ' ') o += '+';
    else {
      char b[4];
      snprintf(b, sizeof(b), "%%%02X", (uint8_t)c);
      o += b;
    }
  }
  return o;
}

static void logHeap(const char* what) {
  Serial.printf("Cover: %s (free memory %u, largest block %u)\n", what,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

// Look up the cover and download the JPEG into artChunks. Returns true on success.
// Memory is tight, so the picture buffer is reserved only after the search.
static bool downloadCover(const char* key) {
  NetworkClientSecure tls;
  tls.setInsecure();  // public images only; no secrets are sent
  NetworkClient plain;  // pictures: plain HTTP needs ~40 KB less memory
  HTTPClient http;
  http.setTimeout(8000);
  http.setReuse(false);  // new connection for each request (different servers)

  String url = "https://itunes.apple.com/search?entity=song&limit=1&term=" + urlEncode(key);
  if (!http.begin(tls, url)) return false;
  int code = http.GET();
  if (code != 200)
    Serial.printf("Cover: search HTTP %d (%s)\n", code, http.errorToString(code).c_str());
  String body = code == 200 ? http.getString() : String();
  http.end();
  tls.stop();
  int i = body.indexOf("\"artworkUrl100\":\"");
  if (i < 0) {
    Serial.printf("Cover: not found (HTTP %d)\n", code);
    return false;
  }
  i += 17;
  int j = body.indexOf('"', i);
  if (j < 0) return false;
  String art = body.substring(i, j);
  body = String();
  if (artWantNew) return false;  // song changed meanwhile

  // Largest size first; smaller if there is not enough memory.
  static const int SIZES[] = {480, 360, 240};
  for (int si = artSizeIdx; si < 3; si++) {
    int size = SIZES[si];
    String url = art;
    char px[16];
    // "-60": JPEG quality 60, so the large picture fits in memory.
    snprintf(px, sizeof(px), size > 240 ? "%dx%dbb-60" : "%dx%dbb", size, size);
    url.replace("100x100bb", px);
    // First plain HTTP (more memory left for the picture), then HTTPS.
    String plainUrl = url;
    plainUrl.replace("https://", "http://");
    code = -1;
    for (int attempt = 0; attempt < 4 && code != 200; attempt++) {
      if (attempt) vTaskDelay(pdMS_TO_TICKS(300));
      tls.stop();
      plain.stop();
      bool usePlain = attempt < 2;
      if (usePlain ? !http.begin(plain, plainUrl) : !http.begin(tls, url)) return false;
      code = http.GET();
      if (code != 200) {
        Serial.printf("Cover: picture %s %d (%s)\n", usePlain ? "HTTP" : "HTTPS", code,
                      http.errorToString(code).c_str());
        http.end();
      }
    }
    if (code != 200) continue;  // try the next size
    int len = http.getSize();
    Serial.printf("Cover: loading %dx%d, %d bytes\n", size, size, len);
    size_t reserve = 12 * 1024;  // keep memory for Bluetooth and Wi-Fi
    bool fits = len < 0 || (size_t)len + reserve < heap_caps_get_free_size(MALLOC_CAP_8BIT);
    bool ok = fits;
    uint32_t n = 0;
    if (fits) {
      auto* st = http.getStreamPtr();
      uint32_t t0 = millis();
      while (http.connected() && (len < 0 || (int)n < len) && millis() - t0 < 10000) {
        if (n == (uint32_t)artChunkCount * ART_CHUNK) {  // need a new piece
          uint8_t* c = nullptr;
          if (artChunkCount < ART_MAX_CHUNKS &&
              heap_caps_get_free_size(MALLOC_CAP_8BIT) > reserve)
            c = (uint8_t*)heap_caps_malloc(ART_CHUNK, MALLOC_CAP_8BIT);
          if (!c) {
            ok = false;
            break;
          }
          artChunks[artChunkCount++] = c;
        }
        size_t room = (uint32_t)artChunkCount * ART_CHUNK - n;
        size_t av = st->available();
        if (av) {
          uint32_t o = n % ART_CHUNK;
          n += st->readBytes(artChunks[n / ART_CHUNK] + o, min(min(av, room), (size_t)(ART_CHUNK - o)));
        } else {
          vTaskDelay(pdMS_TO_TICKS(5));
        }
      }
    }
    http.end();
    tls.stop();
    plain.stop();
    if (ok && n >= 100) {
      artJpgLen = n;
      // Progressive JPEGs (marker FF C2) cannot be decoded here.
      bool progressive = false;
      uint32_t lim = min(n, ART_CHUNK);
      for (uint32_t k = 0; k + 1 < lim; k++) {
        if (artChunks[0][k] != 0xFF) continue;
        uint8_t m = artChunks[0][k + 1];
        if (m == 0xC2) progressive = true;
        if (m == 0xC0 || m == 0xC2 || m == 0xDA) break;
      }
      Serial.printf("Cover: %dx%d, %u bytes%s\n", size, size, (unsigned)n,
                    progressive ? ", progressive (cannot be shown)" : "");
      if (!progressive) {
        artSizeIdx = si;
        return true;
      }
      freeCover();
      continue;
    }
    freeCover();
    Serial.printf("Cover: stopped at %u of %d bytes\n", (unsigned)n, len);
    logHeap("trying smaller");
    if (artWantNew) return false;
  }
  return false;
}

static void artTask(void*) {
  logHeap("connecting Wi-Fi");
  wifiUp();
  logHeap("after Wi-Fi start");
  for (;;) {
    if (artRetry) {  // last picture could not be shown: next smaller size
      artRetry = false;
      if (artSizeIdx < 2) {
        artSizeIdx = artSizeIdx + 1;
        artWantNew = true;
      } else {
        freeCover();
        Serial.println("Cover: no size could be shown");
      }
    }
    if (!artWantNew) {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    char key[sizeof(artWant)];
    taskENTER_CRITICAL(&trackMux);
    strlcpy(key, artWant, sizeof(key));
    artWantNew = false;
    taskEXIT_CRITICAL(&trackMux);

    // Hide the old cover and give its memory back.
    artValid = false;
    vTaskDelay(pdMS_TO_TICKS(300));  // let a running screen update finish
    freeCover();
    if (!key[0]) continue;

    bool ok = wifiUp() && downloadCover(key);
    // A JPEG starts with FF D8.
    if (ok && artJpgLen > 2 && artChunks[0][0] == 0xFF && artChunks[0][1] == 0xD8 && !artWantNew) {
      artValid = true;
    } else {
      if (ok) Serial.println("Cover: download is not a picture");
      freeCover();
    }
  }
}

static void setupCover() {
  if (coverEnabled) return;  // already running
  if (prefs.isKey("ssid")) prefs.getString("ssid", wifiSsid, sizeof(wifiSsid));
  if (prefs.isKey("pass")) prefs.getString("pass", wifiPass, sizeof(wifiPass));
  if (!wifiSsid[0]) {
    Serial.println("Cover: no Wi-Fi set. Over USB serial type: ssid <name>, then pass <password>");
    return;
  }
  coverEnabled = true;
  xTaskCreate(artTask, "cover", 12288, nullptr, 1, nullptr);
}

// Runs in loop(): ask for a new cover when the song changes.
static void checkCoverWanted() {
  if (!coverEnabled) return;
  static uint32_t last = 0;
  if (millis() - last < 500) return;
  last = millis();
  char key[sizeof(artWant)];
  taskENTER_CRITICAL(&trackMux);
  if (trackTitle[0] && trackArtist[0]) snprintf(key, sizeof(key), "%s %s", trackTitle, trackArtist);
  else strlcpy(key, trackTitle, sizeof(key));
  bool changed = strcmp(key, artWant) != 0;
  if (changed) {
    strlcpy(artWant, key, sizeof(artWant));
    artWantNew = true;
    artValid = false;
    artSizeIdx = 0;
  }
  taskEXIT_CRITICAL(&trackMux);
}

// AMS notification: [EntityID, AttributeID, Flags, UTF-8 value...]
static volatile int8_t phonePlaying = -1;  // iPhone: 1 playing, 0 paused, -1 unknown

static void onAmsEntityUpdate(NimBLERemoteCharacteristic*, uint8_t* d, size_t len, bool) {
  if (len >= 4 && d[0] == 0 && d[1] == 1) {  // Player: PlaybackInfo "state,rate,time"
    phonePlaying = (d[3] == '1' || d[3] == '2' || d[3] == '3') ? 1 : 0;
    return;
  }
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

// ---- Notifications --------------------------------------------------------
static constexpr int ANCS_QUEUE = 8;
static uint32_t ancsQueueUid[ANCS_QUEUE];
static uint8_t ancsQueueCat[ANCS_QUEUE];
static volatile uint8_t ancsHead = 0, ancsTail = 0;
static volatile bool ancsBusy = false;  // waiting for an attribute reply
static uint32_t ancsRequestAt = 0;
static uint8_t dsBuf[600];  // Data Source reply, may come in several parts
static size_t dsLen = 0;
static uint32_t dsUid = 0;
static uint8_t dsCat = 0;

// Turn an app's bundle ID into the name the Watch would show.
static void appNameFromBundle(const char* id, uint8_t cat, char* out, size_t n) {
  static const char* const MAP[][2] = {
      {"com.apple.MobileSMS", "Messages"}, {"com.apple.mobilephone", "Phone"},
      {"com.apple.mobilemail", "Mail"}, {"com.apple.mobilecal", "Calendar"},
      {"com.apple.reminders", "Reminders"}, {"com.apple.facetime", "FaceTime"},
      {"com.apple.mobiletimer", "Clock"}, {"com.apple.Health", "Health"},
      {"com.apple.news", "News"}, {"com.apple.Home", "Home"},
      {"com.apple.findmy", "Find My"}, {"com.apple.shortcuts", "Shortcuts"},
      {"net.whatsapp.WhatsApp", "WhatsApp"}, {"ph.telegra.Telegraph", "Telegram"},
      {"org.whispersystems.signal", "Signal"}, {"com.facebook.Messenger", "Messenger"},
      {"com.facebook.Facebook", "Facebook"}, {"com.burbn.instagram", "Instagram"},
      {"com.atebits.Tweetie2", "X"}, {"com.google.Gmail", "Gmail"},
      {"com.microsoft.Office.Outlook", "Outlook"}, {"com.microsoft.skype.teams", "Teams"},
      {"com.tinyspeck.chatlyio", "Slack"}, {"com.hammerandchisel.discord", "Discord"},
      {"com.spotify.client", "Spotify"}, {"com.google.ios.youtube", "YouTube"},
  };
  for (auto& m : MAP)
    if (strcasecmp(id, m[0]) == 0) { strlcpy(out, m[1], n); return; }
  const char* last = strrchr(id, '.');
  last = last ? last + 1 : id;
  if (*last) {
    strlcpy(out, last, n);
    if (out[0] >= 'a' && out[0] <= 'z') out[0] -= 32;
    return;
  }
  static const char* const CAT[] = {"Notification", "Phone", "Missed Call", "Voicemail",
                                    "Social", "Calendar", "Mail", "News", "Fitness",
                                    "Finance", "Location", "Entertainment"};
  strlcpy(out, cat < 12 ? CAT[cat] : CAT[0], n);
}

// Notification Source: [EventID, Flags, Category, Count, UID(4)]
static void onAncsNotificationSource(NimBLERemoteCharacteristic*, uint8_t* d, size_t len, bool) {
  if (len < 8) return;
  uint8_t event = d[0], flags = d[1], cat = d[2];
  uint32_t uid = d[4] | (d[5] << 8) | (d[6] << 16) | ((uint32_t)d[7] << 24);
  taskENTER_CRITICAL(&notifMux);
  if (event == 0 && !(flags & 0x04)) {  // added, and not an old one (PreExisting)
    uint8_t next = (ancsHead + 1) % ANCS_QUEUE;
    if (next != ancsTail) {
      ancsQueueUid[ancsHead] = uid;
      ancsQueueCat[ancsHead] = cat;
      ancsHead = next;
    }
  } else if (event == 2) {  // removed (e.g. call answered or read on the phone)
    ancsRemovedUid = uid;
    ancsRemoved = true;
  }
  taskEXIT_CRITICAL(&notifMux);
}

// Data Source: [0, UID(4), {AttrID, Len(2), Data}...]
static void onAncsDataSource(NimBLERemoteCharacteristic*, uint8_t* d, size_t len, bool) {
  if (dsLen + len > sizeof(dsBuf)) {
    dsLen = 0;
    ancsBusy = false;
    return;
  }
  memcpy(dsBuf + dsLen, d, len);
  dsLen += len;
  if (dsLen < 5 || dsBuf[0] != 0) return;

  const uint8_t* val[4] = {};
  uint16_t vlen[4] = {};
  int found = 0;
  size_t p = 5;
  while (p + 3 <= dsLen) {
    uint8_t id = dsBuf[p];
    uint16_t l = dsBuf[p + 1] | (dsBuf[p + 2] << 8);
    if (p + 3 + l > dsLen) return;  // rest still coming
    if (id < 4) { val[id] = dsBuf + p + 3; vlen[id] = l; }
    p += 3 + l;
    found++;
  }
  if (found < 3) return;

  char bundle[64] = "";
  if (val[0]) {
    size_t l = vlen[0] < sizeof(bundle) - 1 ? vlen[0] : sizeof(bundle) - 1;
    memcpy(bundle, val[0], l);
    bundle[l] = 0;
  }
  taskENTER_CRITICAL(&notifMux);
  incoming.uid = dsUid;
  incoming.category = dsCat;
  taskEXIT_CRITICAL(&notifMux);
  appNameFromBundle(bundle, dsCat, incoming.app, sizeof(incoming.app));
  toDisplayText(val[1] ? val[1] : (const uint8_t*)"", vlen[1], incoming.title, sizeof(incoming.title));
  toDisplayText(val[3] ? val[3] : (const uint8_t*)"", vlen[3], incoming.message, sizeof(incoming.message));
  incomingReady = true;
  dsLen = 0;
  ancsBusy = false;
}

// Runs in loop(): ask the phone for the text of the next new notification.
static void ancsService() {
  if (!ancsControl || !bleConnected) return;
  if (ancsBusy && millis() - ancsRequestAt < 3000) return;
  if (incomingReady) return;  // let loop() show the previous one first
  uint32_t uid;
  uint8_t cat;
  taskENTER_CRITICAL(&notifMux);
  bool any = ancsTail != ancsHead;
  if (any) {
    uid = ancsQueueUid[ancsTail];
    cat = ancsQueueCat[ancsTail];
    ancsTail = (ancsTail + 1) % ANCS_QUEUE;
  }
  taskEXIT_CRITICAL(&notifMux);
  if (!any) return;

  dsLen = 0;
  dsUid = uid;
  dsCat = cat;
  ancsBusy = true;
  ancsRequestAt = millis();
  // Get Notification Attributes: AppIdentifier, Title (max 64), Message (max 200)
  uint8_t cmd[] = {0, (uint8_t)uid, (uint8_t)(uid >> 8), (uint8_t)(uid >> 16),
                   (uint8_t)(uid >> 24), 0, 1, 64, 0, 3, 200, 0};
  if (!ancsControl->writeValue(cmd, sizeof(cmd), true)) ancsBusy = false;
}

// Answer (positive) or decline (negative) a notification, e.g. a call.
static void ancsAction(uint32_t uid, bool positive) {
  if (!ancsControl || !bleConnected) return;
  uint8_t cmd[] = {2, (uint8_t)uid, (uint8_t)(uid >> 8), (uint8_t)(uid >> 16),
                   (uint8_t)(uid >> 24), (uint8_t)(positive ? 0 : 1)};
  ancsControl->writeValue(cmd, sizeof(cmd), true);
}

// Android / app: "App\nTitle\nMessage"
class NotifyCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo&) override {
    NimBLEAttValue v = c->getValue();
    const uint8_t* d = v.data();
    size_t len = v.size(), start[3] = {0, len, len}, end[3] = {len, len, len};
    int part = 0;
    for (size_t i = 0; i < len && part < 2; i++)
      if (d[i] == '\n') { end[part] = i; start[++part] = i + 1; }
    if (part >= 1) end[part] = len;
    char* dst[3] = {incoming.app, incoming.title, incoming.message};
    size_t sz[3] = {sizeof(incoming.app), sizeof(incoming.title), sizeof(incoming.message)};
    if (part == 0) {  // only one line: that is the message
      strlcpy(incoming.app, "Notification", sizeof(incoming.app));
      incoming.title[0] = 0;
      toDisplayText(d, len, incoming.message, sizeof(incoming.message));
    } else {
      for (int k = 0; k < 3; k++) {
        if (k > part) { dst[k][0] = 0; continue; }
        toDisplayText(d + start[k], end[k] - start[k], dst[k], sz[k]);
      }
    }
    incoming.uid = 0;
    incoming.category = 0;
    incomingReady = true;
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
      const uint8_t player[] = {0, 1};  // Player entity: PlaybackInfo
      upd->writeValue(player, sizeof(player), true);
      Serial.println("Apple Media Service: subscribed to song title");
    }
  } else {
    Serial.println("Phone has no Apple Media Service (normal for Android).");
  }

  NimBLERemoteService* ancs = client->getService(NimBLEUUID(ANCS_SERVICE));
  if (ancs) {
    NimBLERemoteCharacteristic* src = ancs->getCharacteristic(NimBLEUUID(ANCS_NOTIF_SOURCE));
    NimBLERemoteCharacteristic* data = ancs->getCharacteristic(NimBLEUUID(ANCS_DATA_SOURCE));
    ancsControl = ancs->getCharacteristic(NimBLEUUID(ANCS_CONTROL_POINT));
    // Data Source first, so no reply is lost.
    if (src && data && ancsControl && data->subscribe(true, onAncsDataSource) &&
        src->subscribe(true, onAncsNotificationSource)) {
      Serial.println("Apple Notification Center Service: subscribed");
    } else {
      ancsControl = nullptr;
    }
  } else {
    Serial.println("Phone has no Apple Notification Center Service.");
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
    lastTitleChangeMs = millis();
    bleSecure = false;
    bleConnHandle = info.getConnHandle();
    remoteCtsChr = nullptr;
    ancsControl = nullptr;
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
    ancsControl = nullptr;
    ancsBusy = false;
    ancsHead = ancsTail = 0;
    setTrack("", "");
    phonePlaying = -1;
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
  NimBLECharacteristic* npNotify = np->createCharacteristic(
      NimBLEUUID(NOWPLAYING_NOTIFY), NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  npNotify->setCallbacks(new NotifyCallbacks());

  // Advertising: the full packet is 31 bytes, so the iPhone requests for the
  // notification service (ANCS) and media service (AMS) are split up
  // (service solicitation, AD type 0x15, 128-bit UUID little-endian).
  auto solicit = [](NimBLEAdvertisementData& d, const char* uuid) {
    NimBLEUUID u(uuid);
    uint8_t ad[18] = {17, 0x15};
    memcpy(ad + 2, u.getValue(), 16);
    d.addData(ad, sizeof(ad));
  };
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData advData, scanData;
  advData.setFlags(0x06);  // general discoverable, no Classic BT
  advData.setAppearance(HID_KEYBOARD);
  advData.addServiceUUID(hid->getHidService()->getUUID());
  solicit(advData, ANCS_SERVICE);
  solicit(scanData, AMS_SERVICE);
  scanData.setShortName("LiveImager");  // full name is read after connecting
  adv->enableScanResponse(true);
  adv->setScanResponseData(scanData);
  adv->setAdvertisementData(advData);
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

// Battery symbol + percent at the top edge (only with a battery fitted).
// Battery colour: green 30-100 %, yellow 11-29 %, red 0-10 %.
static int batteryColour() {
  return batteryPercent >= 30 ? C_PLAY : (batteryPercent >= 11 ? C_YELLOW : C_WARN);
}

// Battery: bar along the top edge made of 100 segments, one per percent,
// filled from the left: 0 % = empty, 1 % = 1 segment ... 100 % = 100.
static constexpr int BATT_BAR_H = COVER_TOP;
static void drawBatterySegments(int count, int col) {
  for (int i = 0; i < count; i++) {
    if (i < 0 || i > 99) continue;
    int x0 = i * W / 100, x1 = (i + 1) * W / 100;
    cv.fillRect(x0, 0, x1 - x0 - 1, BATT_BAR_H, col);  // 1-pixel gap
  }
}

static void drawBattery() {
  if (batteryPercent < 0) return;
  int col = batteryColour();
  drawBatterySegments(batteryPercent, col);
  if (batteryCharging) {
    // Charging animation: one segment after the other is added on the
    // right up to 100 % (1.5 s); the newest one is white.
    uint32_t phase = millis() % 1500;
    int from = batteryPercent >= 98 ? 0 : batteryPercent;
    int count = from + (int)((100 - from) * phase / 1500);
    if (count > from) drawBatterySegments(count, col);
    int i = count - 1;
    if (i >= 0 && i <= 99) {
      int x0 = i * W / 100, x1 = (i + 1) * W / 100;
      cv.fillRect(x0, 0, x1 - x0 - 1, BATT_BAR_H, C_TEXT);
    }
  }
}

// Battery symbol and percentage (brightness page).
static void drawBatteryStatus(int y) {
  if (batteryPercent < 0) return;
  char txt[8];
  snprintf(txt, sizeof(txt), "%d%%", batteryPercent);
  cv.setFont(FONT_BODY);
  cv.setTextSize(1);
  int tw = cv.textWidth(txt);
  const int bw = 46, bh = 24, gap = 12, bolt = batteryCharging ? 22 : 0;
  int x = CX - (bw + 4 + gap + tw + bolt) / 2;
  int col = batteryColour();
  cv.drawRoundRect(x, y - bh / 2, bw, bh, 5, C_TEXT);
  cv.drawRoundRect(x + 1, y - bh / 2 + 1, bw - 2, bh - 2, 4, C_TEXT);
  cv.fillRoundRect(x + bw + 1, y - 4, 4, 8, 1, C_TEXT);
  int fw = (bw - 8) * batteryPercent / 100;
  if (fw > 0) cv.fillRect(x + 4, y - bh / 2 + 4, fw, bh - 8, col);
  cv.setTextColor(C_TEXT);
  cv.setTextDatum(lgfx::textdatum::middle_left);
  cv.drawString(txt, x + bw + 4 + gap, y);
  if (batteryCharging) {  // lightning bolt
    int bx = x + bw + 4 + gap + tw + 12, by = y;
    cv.fillTriangle(bx + 2, by - 13, bx - 6, by + 2, bx + 1, by + 2, C_PLAY);
    cv.fillTriangle(bx - 1, by - 2, bx + 6, by - 2, bx - 2, by + 13, C_PLAY);
  }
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
// Notification screen, like an Apple Watch: app icon and name, title,
// message and a Dismiss button (calls: Decline / Accept).
// ---------------------------------------------------------------------------
static constexpr uint32_t NOTIF_SHOW_MS = 20000;
static constexpr uint32_t CALL_SHOW_MS = 60000;
static constexpr int NOTIF_BTN_Y = 404, NOTIF_BTN_H = 60;

// Break text into lines that fit maxW with the current font. The last line
// ends in "..." if the text is longer.
static int wrapText(const char* s, char out[][76], int maxLines, int maxW) {
  int n = 0;
  char buf[76];
  while (*s && n < maxLines) {
    while (*s == ' ') s++;
    if (!*s) break;
    int len = strlen(s), fit = 0, brk = 0;
    for (int i = 1; i <= len && i < 72; i++) {
      memcpy(buf, s, i);
      buf[i] = 0;
      if (cv.textWidth(buf) > maxW) break;
      fit = i;
      if (s[i] == ' ' || s[i] == 0) brk = i;
    }
    int take = (fit == len) ? fit : (brk > 0 ? brk : fit);
    if (take < 1) take = 1;
    memcpy(out[n], s, take);
    out[n][take] = 0;
    s += take;
    n++;
  }
  while (*s == ' ') s++;
  if (*s && n > 0) {  // text cut off
    char* last = out[n - 1];
    for (;;) {
      snprintf(buf, sizeof(buf), "%s...", last);
      if (cv.textWidth(buf) <= maxW || !last[0]) break;
      last[strlen(last) - 1] = 0;
    }
    strlcpy(last, buf, 76);
  }
  return n;
}

static uint32_t appColour(const char* app) {
  static const char* const GREEN[] = {"Messages", "Phone", "FaceTime", "WhatsApp", "Spotify"};
  static const char* const BLUE[] = {"Mail", "Telegram", "Messenger", "Signal", "Facebook",
                                     "Outlook", "Teams", "Discord", "Calendar"};
  static const char* const RED[] = {"Instagram", "News", "YouTube", "Gmail", "Missed Call"};
  for (auto a : GREEN) if (!strcmp(app, a)) return 0x34C759;
  for (auto a : BLUE) if (!strcmp(app, a)) return 0x0A84FF;
  for (auto a : RED) if (!strcmp(app, a)) return 0xFF375F;
  return GOLD_AMBER;
}

static bool notifIsCall() { return shown.category == 1 && shown.uid != 0; }

// Runs in loop(): show a new notification and hide old ones.
static void updateNotification() {
  if (incomingReady) {
    taskENTER_CRITICAL(&notifMux);
    memcpy(&shown, &incoming, sizeof(shown));
    taskEXIT_CRITICAL(&notifMux);
    incomingReady = false;
    if (!shown.title[0] && !shown.message[0]) return;
    setPaletteEntry(C_APP, appColour(shown.app));
    cv.setTextSize(1);
    cv.setFont(&lgfx::fonts::FreeSansBold18pt7b);
    char t[1][76];
    notifTitle[0] = 0;
    if (wrapText(shown.title[0] ? shown.title : shown.app, t, 1, 392)) strlcpy(notifTitle, t[0], sizeof(notifTitle));
    cv.setFont(FONT_BODY);
    notifLineCount = wrapText(notifIsCall() ? "Incoming call" : shown.message, notifLines, 4, 392);
    notifVisible = true;
    notifShownAt = millis();
    lastActivityMs = millis();
    Serial.printf("Notification: %s | %s | %s\n", shown.app, shown.title, shown.message);
  }
  if (ancsRemoved) {
    ancsRemoved = false;
    if (notifVisible && shown.uid != 0 && shown.uid == ancsRemovedUid) notifVisible = false;
  }
  if (notifVisible &&
      millis() - notifShownAt > (notifIsCall() ? CALL_SHOW_MS : NOTIF_SHOW_MS))
    notifVisible = false;
}

static void drawNotification() {
  cv.setTextSize(1);
  // App icon (round, app colour, first letter) and app name
  cv.fillCircle(CX, 62, 38, C_APP);
  char letter[2] = {shown.app[0] ? shown.app[0] : '!', 0};
  cv.setFont(&lgfx::fonts::FreeSansBold18pt7b);
  cv.setTextDatum(lgfx::textdatum::middle_center);
  cv.setTextColor(C_BG);
  cv.drawString(letter, CX, 62);
  cv.setFont(&lgfx::fonts::FreeSansBold12pt7b);
  cv.setTextColor(C_APP);
  cv.drawString(shown.app, CX, 124);

  // Card with title and message
  cv.fillRoundRect(20, 150, 440, 240, 28, C_BTN);
  cv.setTextDatum(lgfx::textdatum::middle_left);
  cv.setFont(&lgfx::fonts::FreeSansBold18pt7b);
  cv.setTextColor(C_AMBER);
  cv.drawString(notifTitle, 44, 188);
  cv.setFont(FONT_BODY);
  cv.setTextColor(C_TEXT);
  for (int i = 0; i < notifLineCount; i++) cv.drawString(notifLines[i], 44, 232 + i * 40);

  // Buttons
  cv.setTextDatum(lgfx::textdatum::middle_center);
  cv.setFont(&lgfx::fonts::FreeSansBold18pt7b);
  int by = NOTIF_BTN_Y + NOTIF_BTN_H / 2;
  if (notifIsCall()) {
    cv.fillRoundRect(28, NOTIF_BTN_Y, 200, NOTIF_BTN_H, 30, C_WARN);
    cv.fillRoundRect(252, NOTIF_BTN_Y, 200, NOTIF_BTN_H, 30, C_PLAY);
    cv.setTextColor(C_TEXT);
    cv.drawString("Decline", 128, by);
    cv.drawString("Accept", 352, by);
  } else {
    cv.fillRoundRect(110, NOTIF_BTN_Y, 260, NOTIF_BTN_H, 30, C_BTN);
    cv.setTextColor(C_TEXT);
    cv.drawString("Dismiss", CX, by);
  }
}

// Tap while a notification is shown.
static void notificationTap(int x, int y) {
  if (notifIsCall() && y >= NOTIF_BTN_Y - 16) {
    bool accept = x >= CX;
    ancsAction(shown.uid, accept);
    flash(accept ? "Call accepted" : "Call declined", 900);
  }
  notifVisible = false;
}

// ---------------------------------------------------------------------------
// Faces
// ---------------------------------------------------------------------------
static void drawPairingScreen() {
  float pulse = 0.5f + 0.5f * sinf(millis() / 300.0f);
  uint8_t b = 60 + (uint8_t)(150 * pulse);
  // pulsing gold-amber ring (GOLD_AMBER scaled by b)
  setPaletteEntry(C_PULSE, (((GOLD_AMBER >> 16) & 0xFF) * b / 255) << 16 |
                               (((GOLD_AMBER >> 8) & 0xFF) * b / 255) << 8 |
                               ((GOLD_AMBER & 0xFF) * b / 255));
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
}

// ---- Big fonts: drawn here as runs of pixels (respects the clip rect) ------
static int bigTextWidth(const BigFont* f, const char* s) {
  int w = 0;
  for (; *s; s++) {
    uint8_t c = (uint8_t)*s;
    if (c >= f->first && c <= f->last) w += f->glyphs[c - f->first].advance;
  }
  return w;
}

// x = left edge of the text, baseline = y of the baseline.
static void drawBigText(const BigFont* f, const char* s, int x, int baseline, int col) {
  for (; *s; s++) {
    uint8_t c = (uint8_t)*s;
    if (c < f->first || c > f->last) continue;
    const BigGlyph& g = f->glyphs[c - f->first];
    if (x + g.xo < W && x + g.xo + g.w > 0) {
      const uint8_t* bm = f->bitmap + g.offset;
      uint32_t bit = 0;
      for (int yy = 0; yy < g.h; yy++) {
        int run = -1;
        for (int xx = 0; xx < g.w; xx++, bit++) {
          bool on = bm[bit >> 3] & (0x80 >> (bit & 7));
          if (on && run < 0) run = xx;
          if (!on && run >= 0) {
            cv.drawFastHLine(x + g.xo + run, baseline + g.yo + yy, xx - run, col);
            run = -1;
          }
        }
        if (run >= 0) cv.drawFastHLine(x + g.xo + run, baseline + g.yo + yy, g.w - run, col);
      }
    }
    x += g.advance;
  }
}

// ---- Clock page, styled like the iOS Lock Screen (amber) -------------------
// Date line, very large time, and a "Now Playing" card with the song.
static constexpr int CARD_X = 16, CARD_Y = 256, CARD_W = 448, CARD_H = 210;
static constexpr int TITLE_X = 42, TITLE_W = 396;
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


  cv.setTextSize(1);
  cv.setTextDatum(lgfx::textdatum::middle_left);
  cv.setFont(&lgfx::fonts::FreeSansBold12pt7b);
  cv.setTextColor(C_AMBER);
  cv.drawString("NOW PLAYING", TITLE_X, CARD_Y + 36);

  // Title: scrolls right-to-left when it is too long for the card.
  cv.setFont(&lgfx::fonts::FreeSansBold24pt7b);
  cv.setTextColor(title[0] ? C_TEXT : C_DIM);
  const char* shown = title[0] ? title : "Not playing";
  int tw = cv.textWidth(shown);
  int ty = CARD_Y + 102;
  cv.setClipRect(TITLE_X, ty - 34, TITLE_W, 68);
  if (tw <= TITLE_W) {
    cv.drawString(shown, TITLE_X, ty);
  } else {
    uint32_t travel = tw + TITLE_W;
    uint32_t off = ((millis() - trackShownAt) * TICKER_SPEED / 1000) % travel;
    cv.drawString(shown, TITLE_X + TITLE_W - (int)off, ty);
  }
  cv.clearClipRect();

  if (artist[0]) {
    cv.setFont(&lgfx::fonts::FreeSans18pt7b);
    cv.setTextColor(C_AMBER);
    cv.setClipRect(TITLE_X, CARD_Y + 136, TITLE_W, 56);
    cv.drawString(artist, TITLE_X, CARD_Y + 164);
    cv.clearClipRect();
  }
}

// Music note: shown while the cover is loading or if there is none.
static void drawCoverPlaceholder() {
  int cx = CX, cy = 140;
  cv.fillEllipse(cx - 30, cy + 34, 20, 15, C_AMBER);
  cv.fillEllipse(cx + 32, cy + 22, 20, 15, C_AMBER);
  cv.fillRect(cx - 14, cy - 46, 7, 82, C_AMBER);
  cv.fillRect(cx + 48, cy - 58, 7, 82, C_AMBER);
  cv.fillTriangle(cx - 14, cy - 46, cx + 55, cy - 58, cx + 55, cy - 40, C_AMBER);
  cv.fillTriangle(cx - 14, cy - 46, cx + 55, cy - 40, cx - 14, cy - 28, C_AMBER);
}
static bool songKnown() {
  taskENTER_CRITICAL(&trackMux);
  bool k = trackTitle[0] || trackLine[0];
  taskEXIT_CRITICAL(&trackMux);
  return k;
}

static void drawClockFace() {
  if (songKnown()) {
    // Album cover of the song, over the whole screen (drawn onto the panel
    // in render()). While there is none: music note and song card.
    if (!artValid) drawCoverPlaceholder();
    drawNowPlayingCard();
    return;
  }
  // Nothing playing: the time.
  char buf[16];
  struct tm t = {};
  if (timeValid) {
    time_t now = time(nullptr);
    gmtime_r(&now, &t);
    strftime(buf, sizeof(buf), "%H:%M", &t);
  } else {
    strlcpy(buf, "00:00", sizeof(buf));
  }
  int tw = bigTextWidth(&ClockDigits, buf);
  drawBigText(&ClockDigits, buf, CX - tw / 2, 196, timeValid ? C_AMBER : C_GHOST);
  if (!timeValid) {
    cv.setTextSize(1);
    cv.setTextDatum(lgfx::textdatum::middle_center);
    cv.setFont(FONT_BODY);
    cv.setTextColor(C_TEXT);
    cv.drawString(bleConnected ? "Waiting for time" : "Connect phone", CX, 133);
  }
  drawNowPlayingCard();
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
  drawBatteryStatus(42);
  cv.setTextDatum(lgfx::textdatum::middle_center);
  cv.setTextSize(1);
  drawSun(CX, 96, 18, C_AMBER);

  cv.setFont(&lgfx::fonts::FreeSansBold18pt7b);
  cv.setTextColor(C_DIM);
  cv.drawString("Brightness", CX, 156);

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
}

static void render() {
  cv.fillScreen(C_BG);
  bool flashing = flashText && millis() <= flashUntilMs;
  artShow = artValid && artJpgLen > 0 && face == FACE_CLOCK && !notifVisible && !flashing && songKnown();
  if (!artShow) artOnScreen = false;
  if (notifVisible) drawNotification();
  else if (face == FACE_AUDIO) drawAudioFace();
  else if (face == FACE_CLOCK) drawClockFace();
  else drawBrightnessFace();
  drawBattery();
  drawFlash();
  pushFrame();
  if (artShow && !artOnScreen) {
    if (drawCoverOnPanel()) {
      artOnScreen = true;
    } else {
      // Show the music note and song title instead of a black screen, and
      // fetch a smaller picture.
      artValid = false;
      artRetry = true;
    }
  }
}

// ---------------------------------------------------------------------------
// Input: touch (tap / hold / swipe), side buttons, PWR key
// ---------------------------------------------------------------------------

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

// Double tap anywhere (not on a button): pause the music and start Siri.
static constexpr uint32_t DOUBLE_TAP_MS = 350;
static bool tapPending = false;  // first tap waiting for a second one
static uint32_t tapAt = 0;
static int tapX = 0, tapY = 0;

// Start Siri on the iPhone. SIRI_METHOD (config.h):
// 1 = Voice Command key (like the microphone key of an Apple keyboard),
// 2 = hold the Home key (like holding the Home button), 3 = both.
static void holdConsumerKey(uint16_t usage, uint32_t ms) {
  uint8_t press[2] = {(uint8_t)(usage & 0xFF), (uint8_t)(usage >> 8)};
  mediaInput->setValue(press, sizeof(press));
  mediaInput->notify();
  delay(ms);
  uint8_t release[2] = {0, 0};
  mediaInput->setValue(release, sizeof(release));
  mediaInput->notify();
}

static void sendSiri() {
  if (!bleConnected || !mediaInput) return;
  Serial.printf("Siri: method %d\n", SIRI_METHOD);
  if (SIRI_METHOD & 1) holdConsumerKey(USAGE_SIRI, 1000);
  if (SIRI_METHOD == 3) delay(300);
  if (SIRI_METHOD & 2) holdConsumerKey(USAGE_HOME, 1500);
}

static void doubleTap() {
  if (!bleConnected || !mediaInput) {
    flash("Not connected");
    return;
  }
  // Pause: on iPhone the player state is known, so Play/Pause only when
  // playing; otherwise send the plain Pause key.
  if (phonePlaying == 1) sendMediaKey(BUTTONS[BTN_PLAY_INDEX].usage);
  else if (phonePlaying != 0) sendMediaKey(USAGE_PAUSE);
  flash("Siri", 2500);
  render();  // show "Siri" while the key is held
  sendSiri();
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
  // A single tap on the clock acts only when no second tap follows.
  if (tapPending && !down && now - tapAt >= DOUBLE_TAP_MS) {
    tapPending = false;
    if (face == FACE_CLOCK && !notifVisible) face = FACE_AUDIO;
  }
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
      pressedButton = (!notifVisible && face == FACE_AUDIO && bleConnected) ? hitButton(x, y) : -1;
      brPressed = (!notifVisible && face == FACE_BRIGHTNESS) ? hitBrightness(x, y) : BR_NONE;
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
      if (face == FACE_CLOCK && !notifVisible && !held && abs(lx - sx) < 30 && abs(ly - sy) < 30 &&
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

  if (notifVisible) {  // any tap or swipe closes the notification
    notificationTap(sx, sy);
    pressedButton = -1;
    brPressed = BR_NONE;
    return;
  }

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
  } else if (!held && pressedButton < 0 && abs(dx) < 30 && abs(dy) < 30 && pathLen < 60) {
    // Plain tap (not on a button). Two quick taps = double tap.
    // A single tap on the clock goes back to the media page (see above).
    if (tapPending && downAt - tapAt < DOUBLE_TAP_MS && abs(sx - tapX) < 80 &&
        abs(sy - tapY) < 80) {
      tapPending = false;
      doubleTap();
    } else {
      tapPending = true;
      tapAt = now;
      tapX = sx;
      tapY = sy;
    }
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

static const char* sleepReason = "No connection";
static bool sleepPowerOff = true;
static void goToSleep(bool powerOff);

// PWR: short press = Play/Pause, hold 2 s = switch off (lowest power).
static void pollPowerKey() {
  static uint32_t last = 0;
  if (!pmuOk || millis() - last < 100) return;
  last = millis();
  pmu.getIrqStatus();
  if (pmu.isPekeyLongPressIrq()) {
    pmu.clearIrqStatus();
    sleepReason = "Switched off";
    goToSleep(true);
  }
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

// ---------------------------------------------------------------------------
// Sleep after SLEEP_AFTER_MS without a Bluetooth connection, or after
// SLEEP_NO_TITLE_MS without a new song title while connected.
// SLEEP_MODE 1: the power chip switches everything off (a few microamps).
//               A short press of PWR switches it on again; it then starts
//               up and reconnects to the phone by itself.
// SLEEP_MODE 2: light sleep with screen and radio off; +/KEY or BOOT wakes.
// ---------------------------------------------------------------------------
static void drawSleepScreen() {
  cv.fillScreen(C_BG);
  cv.fillCircle(CX, 170, 56, C_AMBER);  // moon
  cv.fillCircle(CX + 28, 150, 50, C_BG);
  cv.setTextSize(1);
  cv.setTextDatum(lgfx::textdatum::middle_center);
  cv.setFont(FONT_BODY);
  cv.setTextColor(C_TEXT);
  cv.drawString(sleepReason, CX, 280);
  cv.setTextColor(C_DIM);
  cv.drawString(sleepPowerOff ? "Press PWR to wake" : "Press a button to wake", CX, 326);
  pushFrame();
}

// powerOff: switch everything off with the power chip (lowest power).
static void goToSleep(bool powerOff) {
  Serial.printf("Going to sleep: %s\n", sleepReason);
  sleepPowerOff = powerOff;
  drawSleepScreen();
  delay(2000);
  lcd.setBrightness(0);
  lcd.sleep();

  if (powerOff && pmuOk) {
    Serial.flush();
    pmu.clearIrqStatus();
    pmu.shutdown();  // all power off; PWR switches it on again
    delay(3000);
    // Still running: the power chip did not switch off (e.g. on USB).
    Serial.println("Power off failed, using light sleep");
  }

  // Light sleep until +/KEY or BOOT is pressed.
  WiFi.mode(WIFI_OFF);
  NimBLEDevice::deinit(true);
  if (pmuOk) pmu.disableALDO3();  // display supply
  if (PIN_BTN_PLUS >= 0) gpio_wakeup_enable((gpio_num_t)PIN_BTN_PLUS, GPIO_INTR_LOW_LEVEL);
  if (PIN_BTN_MINUS >= 0) gpio_wakeup_enable((gpio_num_t)PIN_BTN_MINUS, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  Serial.flush();
  esp_light_sleep_start();

  // Woken up: wait until the buttons are released (BOOT held during a
  // restart would start the download mode), then start again.
  uint32_t t0 = millis();
  while (millis() - t0 < 5000 &&
         ((PIN_BTN_PLUS >= 0 && digitalRead(PIN_BTN_PLUS) == LOW) ||
          (PIN_BTN_MINUS >= 0 && digitalRead(PIN_BTN_MINUS) == LOW)))
    delay(10);
  delay(50);
  ESP.restart();
}

static void checkSleep() {
  if (SLEEP_MODE == 0) return;
  static uint32_t lastLinkMs = 0;
  uint32_t now = millis();
  uint32_t from, limit;
  if (bleConnected) {
    // Connected: sleep when the song title has not changed for a while.
    lastLinkMs = now;
    from = lastTitleChangeMs;
    limit = SLEEP_NO_TITLE_MS;
    sleepReason = "No new song";
  } else {
    from = lastLinkMs;
    limit = SLEEP_AFTER_MS;
    sleepReason = "No connection";
  }
  // Touching the screen or a button also keeps it awake.
  if ((int32_t)(lastActivityMs - from) > 0) from = lastActivityMs;
  uint32_t idle = now - from;
  if (idle >= limit) {
    goToSleep(SLEEP_MODE == 1);
  } else if (idle + 10000 >= limit) {
    static char msg[24];
    snprintf(msg, sizeof(msg), "Sleep in %lu s", (unsigned long)((limit - idle + 999) / 1000));
    flash(msg, 300);
  }
}

// Serial commands (115200 baud, end each line with Enter):
//   T YYYY-MM-DD HH:MM:SS   set the clock
//   ssid <Wi-Fi name>       set the Wi-Fi name (for album covers)
//   pass <Wi-Fi password>   set the Wi-Fi password
//   wifi                    show the Wi-Fi setting and load the cover again
//   wifi off                forget the Wi-Fi setting
static void serialHelp() {
  Serial.println("Commands:");
  Serial.println("  T YYYY-MM-DD HH:MM:SS   set the clock");
  Serial.println("  ssid <Wi-Fi name>       Wi-Fi name for album covers");
  Serial.println("  pass <Wi-Fi password>   Wi-Fi password");
  Serial.println("  wifi                    show Wi-Fi setting, load cover again");
  Serial.println("  wifi off                forget the Wi-Fi setting");
}

static void wifiChanged() {
  if (WiFi.getMode() != WIFI_OFF) WiFi.disconnect();  // use the new name/password
  if (!coverEnabled) setupCover();
  taskENTER_CRITICAL(&trackMux);
  artWant[0] = 0;  // look up the cover of the current song again
  taskEXIT_CRITICAL(&trackMux);
}

static void handleCommand(char* line) {
  int Y, M, D, h, m, s;
  if ((line[0] == 'T' || line[0] == 't') && line[1] == ' ' &&
      sscanf(line + 1, " %d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &s) == 6) {
    uint8_t d[7] = {(uint8_t)(Y & 0xFF), (uint8_t)(Y >> 8), (uint8_t)M,
                    (uint8_t)D, (uint8_t)h, (uint8_t)m, (uint8_t)s};
    if (!applyCurrentTime(d, sizeof(d), "serial")) Serial.println("Invalid time");
  } else if (strncasecmp(line, "ssid ", 5) == 0 && line[5]) {
    strlcpy(wifiSsid, line + 5, sizeof(wifiSsid));
    prefs.putString("ssid", wifiSsid);
    Serial.printf("Wi-Fi name saved: \"%s\". Now type: pass <password>\n", wifiSsid);
    wifiChanged();
  } else if (strncasecmp(line, "pass ", 5) == 0) {
    strlcpy(wifiPass, line + 5, sizeof(wifiPass));
    prefs.putString("pass", wifiPass);
    Serial.printf("Wi-Fi password saved (%u characters).\n", (unsigned)strlen(wifiPass));
    wifiChanged();
  } else if (strcasecmp(line, "wifi off") == 0) {
    wifiSsid[0] = wifiPass[0] = 0;
    prefs.putString("ssid", "");
    prefs.putString("pass", "");
    artValid = false;
    Serial.println("Wi-Fi setting removed. No album covers.");
  } else if (strcasecmp(line, "wifi") == 0) {
    if (!wifiSsid[0]) {
      Serial.println("No Wi-Fi set. Type: ssid <name>, then pass <password>");
    } else {
      Serial.printf("Wi-Fi name: \"%s\", password: %u characters.\n", wifiSsid,
                    (unsigned)strlen(wifiPass));
      Serial.println("Loading the cover of the current song again (see messages below).");
      wifiChanged();
    }
  } else {
    serialHelp();
  }
}

static void handleSerial() {
  static char line[112];
  static uint8_t n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r' || c == '\n') {
      line[n] = 0;
      if (n) {
        Serial.println();  // end the echoed line
        handleCommand(line);
      }
      n = 0;
    } else if ((c == 8 || c == 127) && n > 0) {  // backspace
      n--;
      Serial.print("\b \b");
    } else if (c >= 32 && n < sizeof(line) - 1) {
      line[n++] = c;
      Serial.write(c);  // echo, so typed text shows in simple terminals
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
  setupCover();
  lastActivityMs = millis();
}

void loop() {
  handleTouch();
  btnPlus.poll();
  btnMinus.poll();
  pollPowerKey();
  handleSerial();
  ancsService();
  updateNotification();
  checkCoverWanted();
  checkSleep();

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

#if AMOLED_REFRESH_MS > 0
  static uint32_t lastRefresh = 0;
  if (millis() - lastRefresh >= AMOLED_REFRESH_MS) {
    lastRefresh = millis();
    amoledRefresh();
  }
#endif

  static uint32_t lastDraw = 0;
  if (millis() - lastDraw >= 40) {
    lastDraw = millis();
    render();
  }
}
