# LiveImager Remote — Waveshare ESP32-C6-Touch-AMOLED-2.16

Firmware for the Waveshare **ESP32-C6-Touch-AMOLED-2.16**: an ESP32-C6 with a 2.16" 480×480 AMOLED (CO5300), CST9220 touch, AXP2101 battery management and a PCF85063 real-time clock.

It works like the earlier ESP32-C3 version, adapted to this board:

* **Bluetooth on and visible** as **"LiveImager Remote"** ("Just Works" pairing, no PIN).
* **Page 1, Media:** amber-coloured square buttons for Previous, Play/Pause and Next, with Mute below. Text uses the iPhone default size (17 pt). Volume is on the side buttons.
* **Page 3, Clock:** amber, in the style of the iPhone Lock Screen: the **album cover of the playing song over the whole screen** (below the battery bar). While the cover loads or if there is none: a music note and the song title; when nothing is playing: the large time. No amber boxes behind the text. The song title (scrolls when it is long) and the artist.
* **On the clock page, swipe left = next song, swipe right = previous song.** A short "Next song" message confirms it. To leave the clock page, tap it (goes to the media page) or **draw a circle**: clockwise = next page, counter-clockwise = previous page.
* After 10 s without activity it switches to the clock. **Tap** the clock to go back to the media page. **Swipe left or right** to move between the three pages: Media, Brightness, Clock (on the clock page the swipe changes the song instead). **Swipe up** for a brighter screen and **swipe down** for a darker one (10 % per swipe, on every page). Long-press the clock to re-read the time.
* **Page 2, Brightness:** battery symbol and percentage at the top. Drag the slider or tap − / + (10 % steps). The setting is saved and kept after switching off.
* **Side buttons:** **+/KEY** = Volume +, **BOOT/−** = Volume −, **PWR** (short press) = Play/Pause, **hold PWR for 2 s = switch off** (lowest power; a short press of PWR switches it on again). Hold + or − to repeat.
* **Battery:** a bar along the top edge of the screen made of **100 segments, one per percent, filled from the left**: 0 % = empty, 1 % = 1 segment, 2 % = 2 segments … 100 % = all 100. **Green 30–100 %, yellow 11–29 %, red 0–10 %.** While charging, segment after segment is added on the right up to 100 %; the newest one is white. The **Brightness page** also shows the battery symbol and the percentage (with a lightning bolt while charging). The level is also sent to the phone as the Bluetooth battery level.
* **Double tap** anywhere that is not a button: **pauses the music and starts Siri** (iPhone). Siri is started with the Voice Command key held for 1 s (like the microphone key of an Apple keyboard). If Siri does not start, set `SIRI_METHOD 2` in `config.h` (holds the Home key instead) or `3` (both). On the iPhone, Siri must be on, and **Allow Siri When Locked** must be on if the phone is locked.
* **Colour:** all amber parts are now **gold amber** (`GOLD_AMBER` in `config.h`).
* **Clock keeps running when switched off:** time from the phone is stored in the board's real-time clock. On Android, set it once over USB serial with `T 2026-12-16 18:30:00` at 115200 baud, or from an app. Type any other text over serial to see all commands.

> The ESP32-C6 has Bluetooth Low Energy only (no Classic Bluetooth), so it cannot receive
> Bluetooth audio for its own speaker. It remote-controls the phone's playback.

## Album cover

The clock page shows the cover of the playing song over the whole screen. The phone does not send covers over Bluetooth, so the device looks the song up in **Apple's iTunes catalogue** (the same covers as Apple Music) over **Wi-Fi**:

1. Set your Wi-Fi once over USB (works with the ready-made file from GitHub, 2.4 GHz networks only):
   * Connect the board by USB. In Chrome or Edge open <https://googlechromelabs.github.io/serial-terminal/>, click **Connect** and choose the board's port. (Close the esptool page first: its console cannot send text, and only one page can use the port.) The Arduino IDE *Serial Monitor* at 115200 baud works too.
   * Type `ssid YourWifiName` and press Enter.
   * Type `pass YourWifiPassword` and press Enter.
   * The setting is kept in the device's flash, also after switching off. `wifi` shows the setting and loads the cover again; `wifi off` removes it.
   * Alternatively, enter `WIFI_SSID` and `WIFI_PASSWORD` in `config.h` before building.
2. Wi-Fi stays connected while the device is on (it reconnects by itself). When the song changes, the cover is downloaded (a few seconds).

Only the song title and artist are sent to Apple's search. While loading, or if no cover is found, a music note is shown. When nothing is playing, the time is shown.

## AMOLED screen care

While the screen is on, it is refreshed **every 10 minutes**: for about half a second it goes black, white and black, then the picture comes back **moved by 2 pixels** (it cycles through 9 positions). This helps prevent burn-in of fixed parts such as the clock digits. Change or switch off with `AMOLED_REFRESH_MS` in `config.h` (0 = off).

## Notifications (like an Apple Watch)

* **iPhone:** automatic (Apple Notification Center Service). A new notification appears on any page with the app icon (coloured circle with the app's first letter), the app name, the title and up to four lines of text. Tap anywhere or press **Dismiss** to close it. It also closes by itself after 20 s, or when you read it on the phone.
* **Calls:** shows the caller with **Decline** and **Accept** buttons.
* Notifications that were already on the phone before connecting are not shown.
* If the iPhone was paired before this version, remove the device in the iPhone's Bluetooth settings ("Forget This Device") and pair again, then allow **Share System Notifications** when the iPhone asks.
* **Android:** no built-in service. An app can write `App\nTitle\nMessage` (UTF-8) to characteristic `7F1E0003-5A7C-4B8E-9F3D-2C6A1B0E4D10`.

## Sleep

* After **1 minute without a Bluetooth connection** the device goes to sleep. A "Sleep in 10 s" countdown appears first. Touching the screen or pressing a button starts the minute again.
* **Default (`SLEEP_MODE 1`):** the power chip switches everything off. This uses the least power possible (only a few microamps). **Press PWR briefly to wake it.** It then starts up and reconnects to the phone by itself.
* The **+/KEY** and **BOOT** buttons cannot wake the board from this mode, because they are not connected to the power chip. If you want them to wake it, set `SLEEP_MODE 2` in `config.h` (light sleep: screen and Bluetooth off; uses more power).
* **While connected**, it also goes to sleep when the **song title has not changed for 10 minutes** (for example, music paused or stopped). Touching the screen or a button starts the 10 minutes again. Change this with `SLEEP_NO_TITLE_MS`.
* `SLEEP_MODE 0` switches sleep off. `SLEEP_AFTER_MS` sets the time.

## Song title

* **iPhone:** automatic (Apple Media Service).
* **Android:** an app writes UTF-8 text to service `7F1E0001-5A7C-4B8E-9F3D-2C6A1B0E4D10`, characteristic `7F1E0002-5A7C-4B8E-9F3D-2C6A1B0E4D10`.

## Flash

**Ready-made file:** open the GitHub **Actions** tab → **Build ESP32-C6 AMOLED firmware** → the newest green run → **Artifacts** → `LiveImagerRemote-esp32c6-amoled`.
In Chrome, open <https://espressif.github.io/esptool-js/>, connect the board, and flash `LiveImagerRemoteC6-full.bin` at **0x0**.
If it doesn't connect, hold **BOOT** while plugging in the USB cable.

**Updating later without losing settings:** the full file overwrites the saved settings (Wi-Fi, brightness). For updates, flash only **`LiveImagerRemoteC6.ino.bin` at 0x10000** (it is in the same download). Use the full file at 0x0 only the first time or if the device no longer starts.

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
| Sleep too early, or not wanted | `SLEEP_AFTER_MS`, `SLEEP_NO_TITLE_MS`, `SLEEP_MODE` |
