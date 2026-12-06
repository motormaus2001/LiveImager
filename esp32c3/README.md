# LiveImager Remote — ESP32-C3 firmware

A round Bluetooth remote with a touch screen, built on an ESP32-C3:

* **Bluetooth on and visible:** the device advertises as **"LiveImager Remote"** and pairs with "Just Works" pairing (no PIN). After a disconnect it starts advertising again.
* **Face 1, Audio:** tap Play/Pause, Next, Previous, Volume +, Volume − or Mute, and send it to the phone. The phone sees the device as a Bluetooth media remote (HID), so Spotify, YouTube, the system player and so on all respond.
* **Face 2, Clock:** shows the time and date read from the connected phone.

> The ESP32-C3 has **Bluetooth Low Energy only** and no Classic Bluetooth. It cannot stream or play
> audio itself. It controls the phone's audio playback.

## Board

Made for the **ESP32-2424S012**: an ESP32-C3 with a 1.28" round 240×240 GC9A01 display and CST816 touch, often sold in a round black case. All pins are preset in [`LiveImagerRemote/config.h`](LiveImagerRemote/config.h):

| Part | Pins |
|---|---|
| Display (SPI) | SCLK 6, MOSI 7, CS 10, DC 2, backlight 3 |
| Touch (I2C, 0x15) | SDA 4, SCL 5, INT 0, RST 1 |
| BOOT button | GPIO9 (optional: switches face) |

If colours look wrong, change `LCD_INVERT` or `LCD_BGR`. To turn the picture, change `LCD_ROTATION`.

## Using it

* **Not connected:** a pulsing blue ring and **"Ready to pair"**. Pair it from the phone's Bluetooth settings.
* **Audio face:** tap ⏯ (middle), ⏮ / ⏭ (left / right), Volume + / − (top / bottom) or Mute (bottom right). Hold Volume + or − to keep changing the volume.
* **Clock face:** weekday and large date (top), song title (middle, scrolling) and large digital time (bottom). The seconds run as a blue arc around the edge. After 10 s without touches, the remote switches here by itself. **Tap** the clock to skip to the next song and go back to the media page. Long-press to re-read the time from the phone.
* **Swipe left or right** (or press BOOT) to switch between the faces.

## Where the time comes from

* **iPhone:** works on its own. iOS has the Bluetooth *Current Time Service*, and the remote reads it after pairing and keeps it updated.
* **Android:** Android has no built-in Current Time Service, so the clock shows *"Waiting for time"*. To set it:
  * write the time from an app to the remote's Current Time characteristic (service `0x1805`, characteristic `0x2A2B`, standard 10-byte format). nRF Connect, or later the LiveImager app, can do this, or
  * over USB serial (115200 baud), send `T 2026-12-05 18:30:00`.

  After it is set once, the ESP32 keeps counting the time while powered.

## Song title on the clock face

The clock page scrolls the title and artist of the song that is playing, slowly from right to left.

* **iPhone:** works on its own. The remote reads the *Apple Media Service* after pairing.
* **Android:** Android has no standard way to share the song title over Bluetooth, so an app on the phone must send it. The app writes UTF-8 text, such as `Song - Artist`, to the remote's **Now Playing** characteristic:
  * service `7F1E0001-5A7C-4B8E-9F3D-2C6A1B0E4D10`
  * characteristic `7F1E0002-5A7C-4B8E-9F3D-2C6A1B0E4D10` (write)

Letters like ä, ö, ü and é are shown as ae, oe, ue and e. Emoji and other scripts are left out.

## Build and flash

**Without installing anything:** every push builds the firmware in the **Actions** tab
("Build ESP32-C3 firmware") → open the run → **Artifacts** → `LiveImagerRemote-esp32c3`.
In Chrome, open <https://espressif.github.io/esptool-js/>, connect the board, and flash
`LiveImagerRemote-full.bin` at address **0x0**.

**Arduino IDE:** install the *esp32 by Espressif* boards package, then the libraries **NimBLE-Arduino** (2.x) and **LovyanGFX**.
Open `LiveImagerRemote/LiveImagerRemote.ino`, choose **ESP32C3 Dev Module**, set *USB CDC On Boot: Enabled*, and click Upload.

**PlatformIO:** run `pio run -d esp32c3 -t upload`.

## Pairing

1. Power the board. The screen shows **Ready to pair** with a pulsing ring.
2. On the phone, open **Settings → Bluetooth** and tap **LiveImager Remote**.
3. The screen switches to the playback buttons.
