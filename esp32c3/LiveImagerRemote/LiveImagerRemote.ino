/*
 * LiveImager Remote — ESP32-C3 Bluetooth LE media remote + clock
 *
 *  - Advertises over Bluetooth LE so the phone can find it and pair.
 *  - Face 1 "Audio": select a playback command (Play/Pause, Next, Previous,
 *    Volume +/-, Mute) and send it to the phone as a BLE media remote (HID).
 *  - Face 2 "Clock": shows the time read from the connected phone over the
 *    Bluetooth "Current Time Service" (0x1805).
 *
 *  Note: the ESP32-C3 has Bluetooth LE only (no Classic Bluetooth), so it
 *  cannot receive or play audio itself; it remote-controls the phone's player.
 *
 *  Controls (one button, the BOOT button by default):
 *    short press  : Audio face -> next command    | Clock face -> back to Audio
 *    long press   : Audio face -> send command    | Clock face -> re-read time
 *                   (hold on Volume +/- to repeat)
 *    double-click : switch face (or use the optional face button)
 *
 *  Serial (115200): "T 2026-12-05 18:30:00" sets the clock by hand.
 *
 *  Libraries: NimBLE-Arduino (>= 2.1), U8g2.
 */
#include <Arduino.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>
#include <sys/time.h>
#include <time.h>
#include "config.h"

// ---------------------------------------------------------------------------
// Display
// ---------------------------------------------------------------------------
#if defined(DISPLAY_SSD1306_72X40)
U8G2_SSD1306_72X40_ER_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
#elif defined(DISPLAY_SH1106_128X64)
U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
#else
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
#endif

// ---------------------------------------------------------------------------
// Media commands (HID Consumer Control usage codes)
// ---------------------------------------------------------------------------
struct MediaItem {
  const char* label;
  uint16_t usage;
  bool repeat;  // auto-repeat while the button is held
};

static const MediaItem MEDIA[] = {
    {"Play / Pause", 0x00CD, false},
    {"Next track", 0x00B5, false},
    {"Previous track", 0x00B6, false},
    {"Volume +", 0x00E9, true},
    {"Volume -", 0x00EA, true},
    {"Mute", 0x00E2, false},
};
static const int MEDIA_COUNT = sizeof(MEDIA) / sizeof(MEDIA[0]);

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
static int selected = 0;

static NimBLEServer* server = nullptr;
static NimBLEHIDDevice* hid = nullptr;
static NimBLECharacteristic* mediaInput = nullptr;
static NimBLECharacteristic* localCtsChr = nullptr;
static NimBLERemoteCharacteristic* remoteCtsChr = nullptr;

static volatile bool bleConnected = false;
static volatile bool bleSecure = false;
static volatile uint16_t bleConnHandle = BLE_HS_CONN_HANDLE_NONE;
static volatile uint32_t timeSyncDueMs = 0;  // 0 = nothing scheduled
static volatile bool timeSyncPending = false;
static char peerAddr[18] = "";

static bool timeValid = false;
static uint32_t lastTimeSyncMs = 0;
static const char* timeSource = "";

static const char* flashText = nullptr;  // short feedback message
static uint32_t flashUntilMs = 0;

static void flash(const char* text, uint32_t ms = 900) {
  flashText = text;
  flashUntilMs = millis() + ms;
}

// ---------------------------------------------------------------------------
// Time handling. The Current Time characteristic (0x2A2B) carries local
// wall-clock time, so the system clock runs in "UTC" = phone's local time.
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

// Runs in loop(): GATT client calls block, so never call them from callbacks.
static void syncTimeFromPhone() {
  if (!bleConnected || !server) return;

  if (!remoteCtsChr) {
    NimBLEClient* client = server->getClient(bleConnHandle);
    if (!client) return;
    NimBLERemoteService* cts = client->getService(NimBLEUUID((uint16_t)0x1805));
    if (!cts) {
      Serial.println("Phone has no Current Time Service (normal for Android).");
      if (!timeValid) flash("Phone sends no time", 1500);
      return;
    }
    remoteCtsChr = cts->getCharacteristic(NimBLEUUID((uint16_t)0x2A2B));
    if (!remoteCtsChr) return;
    if (remoteCtsChr->canNotify()) remoteCtsChr->subscribe(true, onRemoteTimeNotify);
  }

  if (remoteCtsChr->canRead()) {
    NimBLEAttValue v = remoteCtsChr->readValue();
    if (applyCurrentTime(v.data(), v.size(), "phone")) flash("Time synced");
  }
}

// ---------------------------------------------------------------------------
// BLE callbacks
// ---------------------------------------------------------------------------
class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo& info) override {
    bleConnected = true;
    bleSecure = false;
    bleConnHandle = info.getConnHandle();
    remoteCtsChr = nullptr;
    snprintf(peerAddr, sizeof(peerAddr), "%s", info.getAddress().toString().c_str());
    Serial.printf("Connected: %s\n", peerAddr);
    NimBLEDevice::startSecurity(info.getConnHandle());  // ask phone to pair/bond
  }

  void onDisconnect(NimBLEServer*, NimBLEConnInfo&, int reason) override {
    bleConnected = false;
    bleSecure = false;
    bleConnHandle = BLE_HS_CONN_HANDLE_NONE;
    remoteCtsChr = nullptr;
    timeSyncPending = false;
    Serial.printf("Disconnected (reason %d), advertising again\n", reason);
  }

  void onAuthenticationComplete(NimBLEConnInfo& info) override {
    bleSecure = info.isEncrypted();
    Serial.printf("Pairing %s (bonded=%d)\n", bleSecure ? "OK" : "FAILED",
                  info.isBonded());
    if (bleSecure) {
      timeSyncDueMs = millis() + 1500;  // give the phone a moment
      timeSyncPending = true;
    }
  }
};

// Lets a phone/app without its own time service write the time to us.
class LocalTimeCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo&) override {
    NimBLEAttValue v = c->getValue();
    applyCurrentTime(v.data(), v.size(), "app");
  }
};

static void setupBle() {
  NimBLEDevice::init(BT_DEVICE_NAME);
  NimBLEDevice::setPower(9);
  // Bonding + Secure Connections, "Just Works" pairing (no PIN needed).
  NimBLEDevice::setSecurityAuth(true, false, true);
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
  hid->startServices();

  // Writable Current Time Service (for Android apps / tools such as nRF Connect).
  NimBLEService* cts = server->createService(NimBLEUUID((uint16_t)0x1805));
  localCtsChr = cts->createCharacteristic(
      NimBLEUUID((uint16_t)0x2A2B),
      NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_ENC);
  localCtsChr->setCallbacks(new LocalTimeCallbacks());
  cts->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->setName(BT_DEVICE_NAME);
  adv->setAppearance(HID_KEYBOARD);
  adv->addServiceUUID(hid->getHidService()->getUUID());
  adv->enableScanResponse(true);
  adv->start();
  Serial.println("Advertising — open Bluetooth on the phone and pair \"" BT_DEVICE_NAME "\"");
}

static void sendMediaKey(uint16_t usage) {
  if (!bleConnected || !mediaInput) {
    flash("Not connected");
    return;
  }
  uint8_t report[2] = {(uint8_t)(usage & 0xFF), (uint8_t)(usage >> 8)};
  mediaInput->setValue(report, sizeof(report));
  mediaInput->notify();
  delay(15);
  uint8_t release[2] = {0, 0};
  mediaInput->setValue(release, sizeof(release));
  mediaInput->notify();
}

// ---------------------------------------------------------------------------
// Buttons
// ---------------------------------------------------------------------------
enum BtnEvent { EV_NONE, EV_SHORT, EV_LONG, EV_REPEAT, EV_DOUBLE };

struct Button {
  int pin;
  bool waitForDouble;
  bool down = false;
  bool longFired = false;
  uint32_t pressedAt = 0;
  uint32_t lastRepeat = 0;
  uint32_t releasedAt = 0;
  uint8_t clicks = 0;
  uint32_t lastChange = 0;

  void begin() {
    if (pin >= 0) pinMode(pin, INPUT_PULLUP);
  }

  BtnEvent poll() {
    if (pin < 0) return EV_NONE;
    uint32_t now = millis();
    bool isDown = digitalRead(pin) == LOW;

    if (isDown != down && now - lastChange > 25) {  // debounce
      lastChange = now;
      down = isDown;
      if (down) {
        pressedAt = now;
        longFired = false;
      } else if (!longFired) {
        if (!waitForDouble) return EV_SHORT;
        clicks++;
        releasedAt = now;
        if (clicks >= 2) {
          clicks = 0;
          return EV_DOUBLE;
        }
      }
    }

    if (down && !longFired && now - pressedAt >= LONG_PRESS_MS) {
      longFired = true;
      lastRepeat = now;
      clicks = 0;
      return EV_LONG;
    }
    if (down && longFired && now - lastRepeat >= 200) {
      lastRepeat = now;
      return EV_REPEAT;
    }
    if (!down && clicks == 1 && now - releasedAt > DOUBLE_CLICK_MS) {
      clicks = 0;
      return EV_SHORT;
    }
    return EV_NONE;
  }
};

static Button btnSelect{PIN_BTN_SELECT, PIN_BTN_FACE < 0};
static Button btnFace{PIN_BTN_FACE, false};

static void switchFace() {
  face = (face == FACE_AUDIO) ? FACE_CLOCK : FACE_AUDIO;
}

static void handleButtons() {
  BtnEvent e = btnSelect.poll();
  if (e == EV_DOUBLE) switchFace();

  if (face == FACE_AUDIO) {
    if (e == EV_SHORT) selected = (selected + 1) % MEDIA_COUNT;
    if (e == EV_LONG) {
      sendMediaKey(MEDIA[selected].usage);
      if (bleConnected) flash("Sent");
    }
    if (e == EV_REPEAT && MEDIA[selected].repeat) sendMediaKey(MEDIA[selected].usage);
  } else {
    if (e == EV_SHORT) switchFace();
    if (e == EV_LONG) {
      if (bleConnected && bleSecure) {
        timeSyncDueMs = millis();
        timeSyncPending = true;
        flash("Syncing...");
      } else {
        flash("Not connected");
      }
    }
  }

  if (btnFace.poll() == EV_SHORT) switchFace();
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------
static bool smallScreen() { return u8g2.getDisplayHeight() < 64; }

static void drawBtIcon(int x, int y) {  // 5x8 Bluetooth rune
  u8g2.drawLine(x + 2, y, x + 2, y + 7);
  u8g2.drawLine(x + 2, y, x + 4, y + 2);
  u8g2.drawLine(x + 4, y + 2, x, y + 5);
  u8g2.drawLine(x + 2, y + 7, x + 4, y + 5);
  u8g2.drawLine(x + 4, y + 5, x, y + 2);
}

static void drawHeader(const char* title) {
  int w = u8g2.getDisplayWidth();
  u8g2.setFont(u8g2_font_5x8_tr);
  u8g2.drawStr(0, 7, title);
  bool blink = (millis() / 500) % 2;
  if (bleConnected || blink) drawBtIcon(w - 6, 0);
  // face indicator dots
  int cx = w / 2 - 4;
  for (int i = 0; i < 2; i++) {
    if (i == face) u8g2.drawDisc(cx + i * 8, 3, 2);
    else u8g2.drawCircle(cx + i * 8, 3, 2);
  }
  u8g2.drawHLine(0, 9, w);
}

static void drawFlash() {
  if (!flashText || millis() > flashUntilMs) return;
  int w = u8g2.getDisplayWidth(), h = u8g2.getDisplayHeight();
  u8g2.setFont(u8g2_font_5x8_tr);
  int tw = u8g2.getStrWidth(flashText) + 6;
  int x = (w - tw) / 2, y = h / 2 - 6;
  u8g2.setDrawColor(0);
  u8g2.drawBox(x, y, tw, 12);
  u8g2.setDrawColor(1);
  u8g2.drawFrame(x, y, tw, 12);
  u8g2.drawStr(x + 3, y + 9, flashText);
}

static void drawAudioFace() {
  int w = u8g2.getDisplayWidth(), h = u8g2.getDisplayHeight();
  drawHeader("Audio");

  if (!bleConnected) {
    u8g2.setFont(u8g2_font_5x8_tr);
    u8g2.drawStr(0, 20, "Pairing mode");
    u8g2.drawStr(0, 30, smallScreen() ? "Find on phone:" : "Pair on the phone:");
    u8g2.drawStr(0, 40, BT_DEVICE_NAME);
    if (!smallScreen()) u8g2.drawStr(0, 60, "Hold BOOT = send");
    return;
  }

  int rowH = smallScreen() ? 10 : 11;
  int rows = (h - 11) / rowH;
  int first = selected - rows / 2;
  if (first < 0) first = 0;
  if (first > MEDIA_COUNT - rows) first = MEDIA_COUNT - rows;
  if (first < 0) first = 0;

  u8g2.setFont(smallScreen() ? u8g2_font_5x8_tr : u8g2_font_6x10_tr);
  for (int r = 0; r < rows && first + r < MEDIA_COUNT; r++) {
    int i = first + r;
    int y = 11 + r * rowH;
    if (i == selected) {
      u8g2.drawBox(0, y, w, rowH);
      u8g2.setDrawColor(0);
    }
    u8g2.drawStr(2, y + rowH - 2, MEDIA[i].label);
    u8g2.setDrawColor(1);
  }
}

static void drawClockFace() {
  int w = u8g2.getDisplayWidth(), h = u8g2.getDisplayHeight();
  drawHeader("Clock");

  if (!timeValid) {
    u8g2.setFont(u8g2_font_5x8_tr);
    u8g2.drawStr(0, 22, "--:--");
    u8g2.drawStr(0, 34, bleConnected ? "Waiting for time" : "Connect phone");
    if (!smallScreen()) u8g2.drawStr(0, 46, "from the phone...");
    return;
  }

  time_t now = time(nullptr);
  struct tm t;
  gmtime_r(&now, &t);
  char hm[6], sec[3], date[20];
  strftime(hm, sizeof(hm), "%H:%M", &t);
  strftime(sec, sizeof(sec), "%S", &t);
  strftime(date, sizeof(date), smallScreen() ? "%a %d %b" : "%a %d %b %Y", &t);

  if (smallScreen()) {
    u8g2.setFont(u8g2_font_logisoso16_tn);
    u8g2.drawStr(0, 30, hm);
    u8g2.setFont(u8g2_font_5x8_tr);
    u8g2.drawStr(54, 30, sec);
    u8g2.drawStr(0, 40, date);
    return;
  }

  u8g2.setFont(u8g2_font_logisoso28_tn);
  int tw = u8g2.getStrWidth(hm);
  int x = (w - tw - 14) / 2;
  u8g2.drawStr(x, 42, hm);
  u8g2.setFont(u8g2_font_6x10_tr);
  u8g2.drawStr(x + tw + 2, 42, sec);

  u8g2.setFont(u8g2_font_6x10_tr);
  u8g2.drawStr((w - u8g2.getStrWidth(date)) / 2, 53, date);

  char status[32];
  uint32_t mins = (millis() - lastTimeSyncMs) / 60000;
  snprintf(status, sizeof(status), "from %s, %lum ago", timeSource, (unsigned long)mins);
  u8g2.setFont(u8g2_font_5x8_tr);
  u8g2.drawStr((w - u8g2.getStrWidth(status)) / 2, h - 1, status);
}

static void render() {
  u8g2.clearBuffer();
  if (face == FACE_AUDIO) drawAudioFace();
  else drawClockFace();
  drawFlash();
  u8g2.sendBuffer();
}

// ---------------------------------------------------------------------------
// Serial: "T YYYY-MM-DD HH:MM:SS"
// ---------------------------------------------------------------------------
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

  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  u8g2.begin();
  u8g2.setContrast(200);

  btnSelect.begin();
  btnFace.begin();

  setupBle();
}

void loop() {
  handleButtons();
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

  static uint32_t lastDraw = 0;
  if (millis() - lastDraw >= 50) {
    lastDraw = millis();
    render();
  }
}
