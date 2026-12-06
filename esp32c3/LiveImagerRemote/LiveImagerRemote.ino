/*
 * LiveImager Remote — ESP32-C3 round-display Bluetooth media remote + clock
 * Board: ESP32-2424S012 (1.28" round 240x240 GC9A01 + CST816 touch)
 *
 *  - Advertises over Bluetooth LE so the phone can find it and pair.
 *  - Face 1 "Audio": touch buttons Play/Pause, Previous, Next, Volume +/-,
 *    Mute. Sent to the phone as a BLE media remote (HID), so the phone's
 *    current player reacts.
 *  - Face 2 "Clock": date, song title and digital time (seconds run as an
 *    arc around the edge), with the time read from the
 *    connected phone (Bluetooth Current Time Service, 0x1805).
 *
 *  Swipe left/right (or press BOOT) to switch faces.
 *  The clock face scrolls the playing song's title (iPhone: automatic via
 *  Apple Media Service; Android/apps: write UTF-8 text to the "Now Playing"
 *  characteristic 7F1E0002-5A7C-4B8E-9F3D-2C6A1B0E4D10).
 *  After 10 s without activity the clock is shown; tapping the clock
 *  skips to the next song and returns to the media page.
 *  Hold Volume +/- to repeat. Long-press the clock to re-read the time.
 *
 *  The ESP32-C3 has Bluetooth LE only, so it cannot play audio itself;
 *  it remote-controls the phone's playback.
 *
 *  Serial (115200): "T 2026-12-05 18:30:00" sets the clock by hand.
 *
 *  Libraries: NimBLE-Arduino (>= 2.1), LovyanGFX (>= 1.1).
 */
#include <Arduino.h>
#include <LovyanGFX.hpp>
#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>
#include <math.h>
#include <sys/time.h>
#include <time.h>
#include "config.h"

// ---------------------------------------------------------------------------
// Display driver configuration
// ---------------------------------------------------------------------------
class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_GC9A01 panel;
  lgfx::Bus_SPI bus;
  lgfx::Light_PWM light;
  lgfx::Touch_CST816S touch;

 public:
  LGFX() {
    {
      auto cfg = bus.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 40000000;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = true;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = PIN_LCD_SCLK;
      cfg.pin_mosi = PIN_LCD_MOSI;
      cfg.pin_miso = -1;
      cfg.pin_dc = PIN_LCD_DC;
      bus.config(cfg);
      panel.setBus(&bus);
    }
    {
      auto cfg = panel.config();
      cfg.pin_cs = PIN_LCD_CS;
      cfg.pin_rst = PIN_LCD_RST;
      cfg.pin_busy = -1;
      cfg.panel_width = 240;
      cfg.panel_height = 240;
      cfg.offset_rotation = 0;
      cfg.readable = false;
      cfg.invert = LCD_INVERT;
      cfg.rgb_order = LCD_BGR;
      cfg.bus_shared = false;
      panel.config(cfg);
    }
    {
      auto cfg = light.config();
      cfg.pin_bl = PIN_LCD_BL;
      cfg.invert = false;
      cfg.freq = 12000;
      cfg.pwm_channel = 1;
      light.config(cfg);
      panel.setLight(&light);
    }
    {
      auto cfg = touch.config();
      cfg.i2c_port = 0;
      cfg.i2c_addr = 0x15;
      cfg.pin_sda = PIN_TOUCH_SDA;
      cfg.pin_scl = PIN_TOUCH_SCL;
      cfg.pin_int = PIN_TOUCH_INT;
      cfg.pin_rst = PIN_TOUCH_RST;
      cfg.freq = 400000;
      cfg.x_min = 0;
      cfg.x_max = 239;
      cfg.y_min = 0;
      cfg.y_max = 239;
      cfg.bus_shared = false;
      cfg.offset_rotation = 0;
      touch.config(cfg);
      panel.setTouch(&touch);
    }
    setPanel(&panel);
  }
};

static LGFX lcd;
static LGFX_Sprite canvas(&lcd);
static bool useCanvas = false;
static lgfx::LovyanGFX* gfx = &lcd;  // where we draw (canvas or screen)

// Colours (RGB888)
static constexpr uint32_t COL_BG = 0x000000;
static constexpr uint32_t COL_RING = 0x1A1F2B;
static constexpr uint32_t COL_BTN = 0x232A38;
static constexpr uint32_t COL_BTN_HI = 0x3D7BFF;
static constexpr uint32_t COL_ACCENT = 0x3D7BFF;
static constexpr uint32_t COL_PLAY = 0x2ECC71;
static constexpr uint32_t COL_TEXT = 0xFFFFFF;
static constexpr uint32_t COL_DIM = 0x7A8394;
static constexpr uint32_t COL_WARN = 0xFF6B4A;

static constexpr int CX = 120, CY = 120;

// ---------------------------------------------------------------------------
// Media buttons (HID Consumer Control usage codes)
// ---------------------------------------------------------------------------
enum Icon { IC_PLAY, IC_PREV, IC_NEXT, IC_VOLUP, IC_VOLDN, IC_MUTE };

struct MediaButton {
  Icon icon;
  uint16_t usage;
  int16_t x, y, r;
  bool repeat;
  const char* name;
};

static const MediaButton BUTTONS[] = {
    {IC_PLAY, 0x00CD, 120, 120, 46, false, "Play/Pause"},
    {IC_PREV, 0x00B6, 38, 120, 32, false, "Previous"},
    {IC_NEXT, 0x00B5, 202, 120, 32, false, "Next"},
    {IC_VOLUP, 0x00E9, 120, 46, 22, true, "Volume +"},
    {IC_VOLDN, 0x00EA, 120, 192, 22, true, "Volume -"},
    {IC_MUTE, 0x00E2, 190, 186, 17, false, "Mute"},
};
static const int BUTTON_COUNT = sizeof(BUTTONS) / sizeof(BUTTONS[0]);
static const int BTN_NEXT_INDEX = 2;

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
enum Face { FACE_AUDIO = 0, FACE_CLOCK = 1 };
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
  hid->setBatteryLevel(100);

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
// Drawing helpers
// ---------------------------------------------------------------------------
static void drawBtRune(int x, int y, int h, uint32_t col) {
  int w = h / 2;
  int top = y - h / 2, bot = y + h / 2;
  for (int o = 0; o < 2; o++) {  // 2 px thick
    gfx->drawLine(x + o, top, x + o, bot, col);
    gfx->drawLine(x + o, top, x + w / 2 + o + w / 4, top + h / 4, col);
    gfx->drawLine(x + w / 2 + o + w / 4, top + h / 4, x - w / 2 + o, y + h / 4, col);
    gfx->drawLine(x + o, bot, x + w / 2 + o + w / 4, bot - h / 4, col);
    gfx->drawLine(x + w / 2 + o + w / 4, bot - h / 4, x - w / 2 + o, y - h / 4, col);
  }
}

static void drawSpeaker(int x, int y, uint32_t col) {
  gfx->fillRect(x - 10, y - 4, 6, 8, col);
  gfx->fillTriangle(x - 5, y, x + 3, y - 9, x + 3, y + 9, col);
}

// Icon artwork is designed at s = 1; play/prev/next are drawn larger.
static void drawIcon(Icon ic, int x, int y, uint32_t col) {
  auto P = [](float v, float s) { return (int)lroundf(v * s); };
  float s;
  switch (ic) {
    case IC_PLAY:  // play triangle + pause bars
      s = 1.3f;
      gfx->fillTriangle(x + P(-16, s), y + P(-13, s), x + P(-16, s), y + P(13, s),
                        x + P(2, s), y, col);
      gfx->fillRect(x + P(6, s), y + P(-12, s), P(5, s), P(24, s), col);
      gfx->fillRect(x + P(14, s), y + P(-12, s), P(5, s), P(24, s), col);
      break;
    case IC_PREV:
      s = 1.35f;
      gfx->fillRect(x + P(-11, s), y + P(-9, s), P(3, s), P(18, s), col);
      gfx->fillTriangle(x + P(-8, s), y, x + P(1, s), y + P(-9, s), x + P(1, s),
                        y + P(9, s), col);
      gfx->fillTriangle(x + P(1, s), y, x + P(10, s), y + P(-9, s), x + P(10, s),
                        y + P(9, s), col);
      break;
    case IC_NEXT:
      s = 1.35f;
      gfx->fillTriangle(x + P(-10, s), y + P(-9, s), x + P(-10, s), y + P(9, s),
                        x + P(-1, s), y, col);
      gfx->fillTriangle(x + P(-1, s), y + P(-9, s), x + P(-1, s), y + P(9, s),
                        x + P(8, s), y, col);
      gfx->fillRect(x + P(8, s), y + P(-9, s), P(3, s), P(18, s), col);
      break;
    case IC_VOLUP:
      drawSpeaker(x - 2, y, col);
      gfx->fillRect(x + 6, y - 1, 10, 3, col);
      gfx->fillRect(x + 10, y - 5, 3, 11, col);
      break;
    case IC_VOLDN:
      drawSpeaker(x - 2, y, col);
      gfx->fillRect(x + 6, y - 1, 10, 3, col);
      break;
    case IC_MUTE:
      gfx->fillRect(x - 8, y - 3, 4, 6, col);
      gfx->fillTriangle(x - 5, y, x + 1, y - 7, x + 1, y + 7, col);
      gfx->drawLine(x + 3, y - 4, x + 9, y + 4, col);
      gfx->drawLine(x + 3, y + 4, x + 9, y - 4, col);
      break;
  }
}

static void drawFaceDots() {
  for (int i = 0; i < 2; i++) {
    int x = CX - 7 + i * 14, y = 226;
    if (i == face) gfx->fillCircle(x, y, 4, COL_ACCENT);
    else gfx->drawCircle(x, y, 4, COL_DIM);
  }
}

static void drawFlash() {
  if (!flashText || millis() > flashUntilMs) return;
  gfx->setFont(&lgfx::fonts::FreeSans9pt7b);
  int w = gfx->textWidth(flashText) + 24;
  gfx->fillRoundRect(CX - w / 2, CY - 16, w, 32, 16, 0x101828);
  gfx->drawRoundRect(CX - w / 2, CY - 16, w, 32, 16, COL_ACCENT);
  gfx->setTextColor(COL_TEXT);
  gfx->setTextDatum(lgfx::textdatum::middle_center);
  gfx->drawString(flashText, CX, CY);
}

// ---------------------------------------------------------------------------
// Faces
// ---------------------------------------------------------------------------
static void drawPairingScreen() {
  uint32_t t = millis();
  float pulse = 0.5f + 0.5f * sinf(t / 300.0f);
  uint8_t b = 60 + (uint8_t)(150 * pulse);
  uint32_t ring = ((uint32_t)(b / 4) << 16) | ((uint32_t)(b / 2) << 8) | b;
  gfx->fillArc(CX, CY, 119, 113, 0, 360, ring);

  gfx->fillCircle(CX, 92, 32, 0x14213D);
  drawBtRune(CX - 1, 92, 34, COL_TEXT);

  gfx->setTextDatum(lgfx::textdatum::middle_center);
  gfx->setTextColor(COL_TEXT);
  gfx->setFont(&lgfx::fonts::FreeSansBold9pt7b);
  gfx->drawString("Ready to pair", CX, 146);
  gfx->setFont(&lgfx::fonts::FreeSans9pt7b);
  gfx->setTextColor(COL_DIM);
  gfx->drawString("Phone > Bluetooth >", CX, 172);
  gfx->setTextColor(COL_ACCENT);
  gfx->drawString(BT_DEVICE_NAME, CX, 194);
  drawFaceDots();
}

static void drawAudioFace() {
  if (!bleConnected) {
    drawPairingScreen();
    return;
  }
  gfx->fillArc(CX, CY, 119, 116, 0, 360, COL_RING);

  bool lit = millis() < litUntilMs;
  for (int i = 0; i < BUTTON_COUNT; i++) {
    const MediaButton& b = BUTTONS[i];
    bool hi = (i == pressedButton) || (lit && i == litButton);
    uint32_t fill = hi ? COL_BTN_HI : (b.icon == IC_PLAY ? 0x1E3B2C : COL_BTN);
    gfx->fillCircle(b.x, b.y, b.r, fill);
    if (b.icon == IC_PLAY) gfx->drawCircle(b.x, b.y, b.r, COL_PLAY);
    drawIcon(b.icon, b.x, b.y, hi ? COL_TEXT : (b.icon == IC_PLAY ? COL_PLAY : COL_TEXT));
  }

  // small connected indicator
  gfx->fillCircle(56, 186, 13, COL_BTN);
  drawBtRune(55, 186, 14, bleSecure ? COL_ACCENT : COL_WARN);
  drawFaceDots();
}

// Song title band in the middle of the clock face, scrolling slowly from
// right to left.
static constexpr int TICKER_X = 24, TICKER_W = 192, TICKER_Y = 98, TICKER_H = 42;
static constexpr int TICKER_SPEED = 30;  // pixels per second

static void drawTrackTicker() {
  char line[sizeof(trackLine)];
  taskENTER_CRITICAL(&trackMux);
  memcpy(line, trackLine, sizeof(line));
  bool changed = trackChanged;
  trackChanged = false;
  taskEXIT_CRITICAL(&trackMux);
  if (changed) trackShownAt = millis();
  if (!line[0]) return;

  gfx->setFont(&lgfx::fonts::FreeSans18pt7b);
  gfx->setTextColor(COL_PLAY);
  gfx->setTextDatum(lgfx::textdatum::middle_left);
  int tw = gfx->textWidth(line);
  int cy = TICKER_Y + TICKER_H / 2;

  gfx->setClipRect(TICKER_X, TICKER_Y, TICKER_W, TICKER_H);
  // Enter at the right edge, leave at the left edge, then start again.
  uint32_t travel = tw + TICKER_W;
  uint32_t offset = ((millis() - trackShownAt) * TICKER_SPEED / 1000) % travel;
  gfx->drawString(line, TICKER_X + TICKER_W - (int)offset, cy);
  gfx->clearClipRect();
}

// Seconds shown as a blue arc running around the edge (starts at 12 o'clock).
static void drawSecondsArc(float sec) {
  float end = 270.0f + sec * 6.0f;  // 0 deg = 3 o'clock, clockwise
  if (end <= 360.0f) {
    gfx->fillArc(CX, CY, 119, 115, 270.0f, end, COL_ACCENT);
  } else {
    gfx->fillArc(CX, CY, 119, 115, 270.0f, 360.0f, COL_ACCENT);
    gfx->fillArc(CX, CY, 119, 115, 0.0f, end - 360.0f, COL_ACCENT);
  }
}

static void drawClockFace() {
  // dial: hour marks
  gfx->fillArc(CX, CY, 119, 115, 0, 360, COL_RING);
  for (int i = 0; i < 12; i++) {
    float a = i * 30 * DEG_TO_RAD;
    gfx->drawWideLine(CX + sinf(a) * 104, CY - cosf(a) * 104, CX + sinf(a) * 111,
                      CY - cosf(a) * 111, 1.2f, COL_DIM);
  }

  gfx->setTextDatum(lgfx::textdatum::middle_center);

  if (!timeValid) {
    gfx->setFont(&lgfx::fonts::FreeSans9pt7b);
    gfx->setTextColor(COL_DIM);
    gfx->drawString(bleConnected ? "Waiting for time" : "Connect phone", CX, 66);
    gfx->setFont(&lgfx::fonts::FreeSansBold24pt7b);
    gfx->setTextColor(0x30384A);
    gfx->drawString("--:--", CX, 170);
    drawTrackTicker();
    drawFaceDots();
    return;
  }

  time_t now = time(nullptr);
  struct tm t;
  gmtime_r(&now, &t);
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  drawSecondsArc(t.tm_sec + tv.tv_usec / 1e6f);

  char buf[24];

  // Weekday (small) and date (large) at the top
  gfx->setFont(&lgfx::fonts::FreeSansBold9pt7b);
  gfx->setTextColor(COL_DIM);
  strftime(buf, sizeof(buf), "%A", &t);
  gfx->drawString(buf, CX, 36);

  gfx->setFont(&lgfx::fonts::FreeSansBold18pt7b);
  gfx->setTextColor(COL_ACCENT);
  strftime(buf, sizeof(buf), "%d %b", &t);
  gfx->drawString(buf, CX, 68);

  // Song title (middle)
  drawTrackTicker();
  gfx->setTextDatum(lgfx::textdatum::middle_center);

  // Digital time (bottom)
  strftime(buf, sizeof(buf), "%H:%M", &t);
  gfx->setFont(&lgfx::fonts::FreeSansBold24pt7b);
  gfx->setTextColor(COL_TEXT);
  gfx->drawString(buf, CX, 170);

  drawFaceDots();
}

static void render() {
  if (useCanvas) gfx = &canvas;
  gfx->fillScreen(COL_BG);
  if (face == FACE_AUDIO) drawAudioFace();
  else drawClockFace();
  drawFlash();
  if (useCanvas) canvas.pushSprite(0, 0);
}

// ---------------------------------------------------------------------------
// Input: touch (tap / hold / swipe) and the optional push button
// ---------------------------------------------------------------------------
static uint32_t lastActivityMs = 0;

static void switchFace() {
  face = (face == FACE_AUDIO) ? FACE_CLOCK : FACE_AUDIO;
}

static int hitButton(int x, int y) {
  for (int i = 0; i < BUTTON_COUNT; i++) {
    int dx = x - BUTTONS[i].x, dy = y - BUTTONS[i].y;
    int r = BUTTONS[i].r + 8;  // a bit of slack for fingers
    if (dx * dx + dy * dy <= r * r) return i;
  }
  return -1;
}

static void handleTouch() {
  static bool down = false;
  static int16_t sx, sy, lx, ly;
  static uint32_t downAt = 0, lastRepeat = 0;
  static bool held = false;

  int32_t x, y;
  bool touching = lcd.getTouch(&x, &y) > 0;
  uint32_t now = millis();

  if (touching) {
    lastActivityMs = now;
    if (!down) {
      down = true;
      held = false;
      sx = lx = x;
      sy = ly = y;
      downAt = now;
      pressedButton = (face == FACE_AUDIO && bleConnected) ? hitButton(x, y) : -1;
    } else {
      lx = x;
      ly = y;
      if (abs(lx - sx) > 25 || abs(ly - sy) > 25) pressedButton = -1;  // swiping
    }

    // hold: repeat volume, or re-sync time on the clock face
    if (now - downAt > 500) {
      if (pressedButton >= 0 && BUTTONS[pressedButton].repeat &&
          now - lastRepeat > 150) {
        lastRepeat = now;
        held = true;
        sendMediaKey(BUTTONS[pressedButton].usage);
      }
      if (face == FACE_CLOCK && !held && abs(lx - sx) < 15 && abs(ly - sy) < 15 &&
          now - downAt > 800) {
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

  if (abs(dx) > 50 && abs(dx) > abs(dy)) {
    switchFace();
  } else if (face == FACE_CLOCK && !held) {
    // Tap on the clock: next song, back to the media page.
    face = FACE_AUDIO;
    if (bleConnected) {
      sendMediaKey(BUTTONS[BTN_NEXT_INDEX].usage);
      litButton = BTN_NEXT_INDEX;
      litUntilMs = now + 400;
    }
  } else if (pressedButton >= 0 && !held) {
    sendMediaKey(BUTTONS[pressedButton].usage);
    litButton = pressedButton;
    litUntilMs = now + 200;
  }
  pressedButton = -1;
}

static void handleButton() {
#if PIN_BTN >= 0
  static bool last = false;
  static uint32_t changed = 0;
  bool d = digitalRead(PIN_BTN) == LOW;
  if (d != last && millis() - changed > 30) {
    changed = millis();
    last = d;
    lastActivityMs = millis();
    if (d) switchFace();
  }
#endif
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

#if PIN_BTN >= 0
  pinMode(PIN_BTN, INPUT_PULLUP);
#endif

  lcd.init();
  lcd.setRotation(LCD_ROTATION);
  lcd.setBrightness(LCD_BRIGHTNESS);
  lcd.fillScreen(COL_BG);

  // Full-screen buffer for flicker-free drawing (16-bit, or 8-bit if low on RAM).
  canvas.setColorDepth(16);
  if (!canvas.createSprite(240, 240)) {
    canvas.setColorDepth(8);
    useCanvas = canvas.createSprite(240, 240) != nullptr;
  } else {
    useCanvas = true;
  }
  Serial.printf("Frame buffer: %s\n", useCanvas ? "yes" : "no (direct drawing)");

  setupBle();
}

void loop() {
  handleTouch();
  handleButton();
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

  if (face == FACE_AUDIO && millis() - lastActivityMs > IDLE_TO_CLOCK_MS) {
    face = FACE_CLOCK;
  }

  static uint32_t lastDraw = 0;
  if (millis() - lastDraw >= 40) {
    lastDraw = millis();
    render();
  }
}
