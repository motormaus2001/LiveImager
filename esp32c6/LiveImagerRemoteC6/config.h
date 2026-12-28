// ---------------------------------------------------------------------------
//  Hardware configuration: Waveshare ESP32-C6-Touch-AMOLED-2.16
//  480x480 AMOLED (CO5300, QSPI), CST9220 touch, AXP2101 power chip,
//  PCF85063 real-time clock. Pins from Waveshare's official Arduino demo.
// ---------------------------------------------------------------------------
#pragma once

// Name shown in the phone's Bluetooth list.
#define BT_DEVICE_NAME "LiveImager Remote"

// Main colour of the screens (0xRRGGBB): gold amber.
#define GOLD_AMBER 0xF7B32BUL

// How the double tap starts Siri on the iPhone:
// 1 = Voice Command key held 1 s, 2 = Home key held 1.5 s, 3 = both.
// If Siri does not start, try 2.
#define SIRI_METHOD 1

// ---- Display (CO5300, QSPI) -----------------------------------------------
#define PIN_LCD_CS   15
#define PIN_LCD_SCLK 0
#define PIN_LCD_D0   1
#define PIN_LCD_D1   2
#define PIN_LCD_D2   3
#define PIN_LCD_D3   4
#define LCD_BRIGHTNESS 200   // 0..255
// Memory access control (picture orientation). Waveshare's demo uses 0x30.
// Try 0x00, 0x60, 0xC0 or 0xA0 if the picture is turned or mirrored.
#define LCD_MADCTL 0x30

// ---- Shared I2C bus (power chip, touch, RTC) --------------------------------
#define PIN_I2C_SDA 8
#define PIN_I2C_SCL 7

// ---- Touch (CST9220, I2C 0x5A) ---------------------------------------------
#define PIN_TOUCH_RST 11
#define PIN_TOUCH_INT 5
// If touches land in the wrong place, change these (0 or 1).
#define TOUCH_SWAP_XY  1
#define TOUCH_INVERT_X 1
#define TOUCH_INVERT_Y 0

// ---- Side buttons ------------------------------------------------------------
// "+/KEY" = Volume +, "BOOT/-" = Volume -, "PWR" (short press) = Play/Pause.
#define PIN_BTN_PLUS  10   // set to -1 to disable
#define PIN_BTN_MINUS 9    // BOOT button

// Re-read the time from the phone this often while connected (ms).
#define TIME_RESYNC_MS (60UL * 60UL * 1000UL)

// ---- Wi-Fi (album covers on the clock page) ------------------------------------
// The cover of the playing song is looked up in Apple's iTunes catalogue
// (the same covers as Apple Music). Easiest: set name and password over USB
// serial (115200 baud): "ssid <name>", then "pass <password>"; they are kept
// in flash. The values here are only used until then. Wi-Fi stays on.
// Wi-Fi is only switched on for the download (2.4 GHz networks only).
#define WIFI_SSID     ""
#define WIFI_PASSWORD ""

// ---- Sleep -------------------------------------------------------------------
// Go to sleep after this long without a Bluetooth connection (ms).
// Touching the screen or pressing a button starts the time again.
#define SLEEP_AFTER_MS (60UL * 1000UL)
// While connected: go to sleep when the song title has not changed for this
// long (ms). Touching the screen or pressing a button starts the time again.
#define SLEEP_NO_TITLE_MS (10UL * 60UL * 1000UL)
// 0 = never sleep
// 1 = switch off completely (lowest power); a short press of PWR wakes it
// 2 = light sleep (screen and Bluetooth off); +/KEY or BOOT wakes it
#define SLEEP_MODE 1

// ---- AMOLED care ---------------------------------------------------------------
// While the screen is on: every AMOLED_REFRESH_MS the screen briefly goes
// black - white - black and the picture is moved by 2 pixels, so that fixed
// parts (like the clock) do not burn in. 0 = off.
#define AMOLED_REFRESH_MS (10UL * 60UL * 1000UL)
