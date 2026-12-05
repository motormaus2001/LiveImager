# LiveImager Remote — ESP32-C3 firmware

A small Bluetooth remote with a display, built on an ESP32-C3:

* **Bluetooth on and visible:** the device advertises as **"LiveImager Remote"** and pairs with "Just Works" pairing (no PIN). After a disconnect it starts advertising again.
* **Face 1, Audio:** pick Play/Pause, Next, Previous, Volume +, Volume − or Mute, and send it to the phone. The phone sees the device as a Bluetooth media remote (HID), so Spotify, YouTube, the system player and so on all respond.
* **Face 2, Clock:** shows the time and date read from the connected phone.

> The ESP32-C3 has **Bluetooth Low Energy only** and no Classic Bluetooth. It cannot stream or play
> audio itself. It controls the phone's audio playback.

## Parts

| Part | Default wiring |
|---|---|
| ESP32-C3 board (DevKitM, SuperMini, XIAO…) | — |
| SSD1306 128×64 I2C OLED | SDA → GPIO5, SCL → GPIO6, VCC → 3V3, GND → GND |
| Button | The on-board **BOOT** button (GPIO9) is used. Nothing to wire. |
| Optional second button | Set `PIN_BTN_FACE` in `config.h`. It switches faces. |

Change the pins or display type in [`LiveImagerRemote/config.h`](LiveImagerRemote/config.h).
Boards with a built-in 0.42" OLED (72×40) are supported: enable `DISPLAY_SSD1306_72X40`.

## Controls (one button)

| Press | Audio face | Clock face |
|---|---|---|
| Short | Next command in list | Back to Audio face |
| Long (0.6 s) | **Send** command (hold on Volume ± to repeat) | Re-read time from phone |
| Double-click | Switch face | Switch face |

## Where the time comes from

* **iPhone:** works on its own. iOS has the Bluetooth *Current Time Service*, and the remote reads it after pairing and keeps it updated.
* **Android:** Android has no built-in Current Time Service, so the clock shows *"Waiting for time"*. To set it:
  * write the time from an app to the remote's Current Time characteristic (service `0x1805`, characteristic `0x2A2B`, standard 10-byte format). nRF Connect, or later the LiveImager app, can do this, or
  * over USB serial (115200 baud), send `T 2026-12-05 18:30:00`.

  After it is set once, the ESP32 keeps counting the time while powered.

## Build and flash

**Without installing anything:** every push builds the firmware in the **Actions** tab
("Build ESP32-C3 firmware") → open the run → **Artifacts** → `LiveImagerRemote-esp32c3`.
In Chrome, open <https://espressif.github.io/esptool-js/>, connect the board, and flash
`LiveImagerRemote-full.bin` at address **0x0**.

**Arduino IDE:** install the *esp32 by Espressif* boards package, then the libraries **NimBLE-Arduino** (2.x) and **U8g2**.
Open `LiveImagerRemote/LiveImagerRemote.ino`, choose **ESP32C3 Dev Module**, set *USB CDC On Boot: Enabled*, and click Upload.

**PlatformIO:** run `pio run -d esp32c3 -t upload`.

## Pairing

1. Power the board. The screen shows **Pairing mode**, and the Bluetooth icon blinks.
2. On the phone, open **Settings → Bluetooth** and tap **LiveImager Remote**.
3. The icon stops blinking. Press the button to choose a command, then hold it to send.
