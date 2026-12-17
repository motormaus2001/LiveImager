# LiveImager Remote — Waveshare ESP32-C6-Touch-AMOLED-2.16

Firmware for the Waveshare **ESP32-C6-Touch-AMOLED-2.16**: an ESP32-C6 with a 2.16" 480×480 AMOLED (CO5300), CST9220 touch, AXP2101 battery management and a PCF85063 real-time clock.

It works like the earlier ESP32-C3 version, adapted to this board:

* **Bluetooth on and visible** as **"LiveImager Remote"** ("Just Works" pairing, no PIN).
* **Page 1, Media:** amber-coloured square buttons for Previous, Play/Pause and Next, with Mute below. Text uses the iPhone default size (17 pt). Volume is on the side buttons.
* **Page 3, Clock:** amber, in the style of the iPhone Lock Screen: the date at the top, the very large time below it, and a "Now Playing" card with the song title (scrolls when it is long) and the artist.
* **On the clock page, swipe left = next song, swipe right = previous song.** A short "Next song" message confirms it. To leave the clock page, tap it (goes to the media page) or **draw a circle**: clockwise = next page, counter-clockwise = previous page.
* After 10 s without activity it switches to the clock. **Tap** the clock to go back to the media page. **Swipe left or right** to move between the three pages: Media, Brightness, Clock (on the clock page the swipe changes the song instead). **Swipe up** for a brighter screen and **swipe down** for a darker one (10 % per swipe, on every page). Long-press the clock to re-read the time.
* **Page 2, Brightness:** drag the slider or tap − / + (10 % steps). The setting is saved and kept after switching off.
* **Side buttons:** **+/KEY** = Volume +, **BOOT/−** = Volume −, **PWR** (short press) = Play/Pause. Hold + or − to repeat.
* **Battery:** the charge level is shown at the top and sent to the phone as the Bluetooth battery level.
* **Clock keeps running when switched off:** time from the phone is stored in the board's real-time clock. On Android, set it once over USB serial with `T 2026-12-16 18:30:00` at 115200 baud, or from an app.

> The ESP32-C6 has Bluetooth Low Energy only (no Classic Bluetooth), so it cannot receive
> Bluetooth audio for its own speaker. It remote-controls the phone's playback.

## Song title

* **iPhone:** automatic (Apple Media Service).
* **Android:** an app writes UTF-8 text to service `7F1E0001-5A7C-4B8E-9F3D-2C6A1B0E4D10`, characteristic `7F1E0002-5A7C-4B8E-9F3D-2C6A1B0E4D10`.

## Flash

**Ready-made file:** open the GitHub **Actions** tab → **Build ESP32-C6 AMOLED firmware** → the newest green run → **Artifacts** → `LiveImagerRemote-esp32c6-amoled`.
In Chrome, open <https://espressif.github.io/esptool-js/>, connect the board, and flash `LiveImagerRemoteC6-full.bin` at **0x0**.
If it doesn't connect, hold **BOOT** while plugging in the USB cable.

**Arduino IDE:** install *esp32 by Espressif* (3.x) and the libraries **NimBLE-Arduino**, **LovyanGFX** and **XPowersLib**.
Open `LiveImagerRemoteC6/LiveImagerRemoteC6.ino` and set *Board* to **ESP32C6 Dev Module**, *USB CDC On Boot* to **Enabled** and *Partition Scheme* to **Huge APP**. Then click Upload.

## If something looks wrong

All settings are in [`LiveImagerRemoteC6/config.h`](LiveImagerRemoteC6/config.h):

| Problem | Change |
|---|---|
| Picture turned or mirrored | `LCD_MADCTL`: try `0x00`, `0x60`, `0xC0`, `0xA0` |
| Touches land in the wrong place | `TOUCH_SWAP_XY`, `TOUCH_INVERT_X`, `TOUCH_INVERT_Y` |
| + button does nothing | `PIN_BTN_PLUS` (default GPIO10) |
| Default brightness on first start | `LCD_BRIGHTNESS` (0–255) |
