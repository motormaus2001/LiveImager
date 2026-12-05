// ---------------------------------------------------------------------------
//  Hardware configuration — change these to match your board and wiring.
// ---------------------------------------------------------------------------
#pragma once

// Name shown in the phone's Bluetooth list.
#define BT_DEVICE_NAME "LiveImager Remote"

// ---- Display --------------------------------------------------------------
// Default: 0.96" / 1.3" SSD1306 128x64 I2C OLED.
// For the common "ESP32-C3 + 0.42 inch OLED" board (72x40, built-in),
// comment out DISPLAY_SSD1306_128X64 and uncomment DISPLAY_SSD1306_72X40.
#define DISPLAY_SSD1306_128X64
// #define DISPLAY_SSD1306_72X40
// #define DISPLAY_SH1106_128X64

#define PIN_I2C_SDA 5
#define PIN_I2C_SCL 6

// ---- Buttons (wired to GND, internal pull-up is used) ----------------------
// GPIO9 is the BOOT button that is already on almost every ESP32-C3 board.
#define PIN_BTN_SELECT 9
// Optional second button that switches between the two faces.
// Set to -1 if you only have one button: then a double-click switches faces.
#define PIN_BTN_FACE -1

// Button timing (milliseconds)
#define LONG_PRESS_MS   600
#define DOUBLE_CLICK_MS 300

// Re-read the time from the phone this often while connected (ms).
#define TIME_RESYNC_MS (60UL * 60UL * 1000UL)
