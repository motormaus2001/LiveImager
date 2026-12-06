// ---------------------------------------------------------------------------
//  Hardware configuration.
//  Default: ESP32-2424S012 — ESP32-C3 with 1.28" round 240x240 GC9A01 display
//  and CST816 capacitive touch.
// ---------------------------------------------------------------------------
#pragma once

// Name shown in the phone's Bluetooth list.
#define BT_DEVICE_NAME "LiveImager Remote"

// ---- Display (GC9A01, SPI) ------------------------------------------------
#define PIN_LCD_SCLK 6
#define PIN_LCD_MOSI 7
#define PIN_LCD_CS   10
#define PIN_LCD_DC   2
#define PIN_LCD_RST  -1
#define PIN_LCD_BL   3      // backlight, must be switched on by software
#define LCD_BRIGHTNESS 160  // 0..255
#define LCD_INVERT   true   // set false if colours look inverted
#define LCD_BGR      false  // set true if red and blue are swapped
#define LCD_ROTATION 0      // 0..3, turn the picture in 90 degree steps

// ---- Touch (CST816, I2C) --------------------------------------------------
#define PIN_TOUCH_SDA 4
#define PIN_TOUCH_SCL 5
#define PIN_TOUCH_INT 0
#define PIN_TOUCH_RST 1

// ---- Optional push button (wired to GND). GPIO9 = BOOT button. -------------
// Short press switches face. Set to -1 to disable.
#define PIN_BTN 9

// Re-read the time from the phone this often while connected (ms).
#define TIME_RESYNC_MS (60UL * 60UL * 1000UL)
