# FC blackbox logger (Waveshare ESP32-S3-LCD-1.47)

Records the INAV blackbox serial stream from the flight controller to the SD card.

## Wiring
| Logger | Flight controller |
|---|---|
| IO1 (RX) | UART6 TX |
| GND | GND |
| 5V | 5V (do not connect USB-C to a PC at the same time without a diode) |

Pins are in `include/config.h`.

## INAV setup
- Ports tab: UART6, enable **Blackbox**, blackbox baud **1000000**.
- Blackbox tab: device **Serial port**; rate: `set blackbox_rate_denom = 1` (or 2) in the CLI, then `save`.
- At 1 Mbaud the link carries at most about 100 kB/s. If INAV wants more, it drops frames itself; the logger cannot fix that.

## Use
- A new file `bb_0001_CraftName.bbl`, `bb_0002_….bbl` … is opened when a blackbox header arrives (the FC arms; INAV and Betaflight) and closed 3 s after the data stops. The craft name comes from the header; streams without a header are ignored (setting **Header check** on the web page).
- Files under 4 KB (line noise) are deleted automatically.
- Open the `.bbl` files in INAV Blackbox Explorer.
- **Settings** (FC baud rate, close-file time, header check) are on the Wi-Fi page and are kept after power off. Match the baud to the INAV/Betaflight Ports tab (blackbox UART). There is no on-device menu.
- **No screen (default build, `HAS_DISPLAY 0` in `include/config.h`):** the LED shows the state. Set `HAS_DISPLAY 1` if the ST7789 screen is fitted; it then shows a status screen and also has brightness and screen-off settings (page and BOOT wake-up, see below).
- Hold BOOT for about 1 s and release to start or stop Wi-Fi (`BBLOG` / `blackbox123`, page `192.168.4.1`) to download or delete logs. Wi-Fi stops by itself when data arrives. Do not download while flying. The page also shows SD usage, a **Settings** form (baud rate, close-file time, header check; saved and applied at once, not possible while logging), and a **Format SD card** link (two confirmations, erases everything, only works when not logging).
- Screen: state, file size, rate, buffer fill and peak, dropped bytes, SD errors. Dropped bytes must stay 0.

- **Screen sleep:** the backlight turns off after the set time without a BOOT press (default 60 s). Press BOOT once to wake it; that press does nothing else. Logging and the LED are not affected.

## LED
- red blinking: no SD card
- short dim-blue tick every 2 s: waiting for the FC
- green, flickering with received data: logging
- red and green alternating: logging, but bytes were dropped
- purple and green alternating: logging, but the UART reported errors
- amber, fast blinking: data arrives but no blackbox header (wrong baud rate?)
- blue: Wi-Fi download

## Build and flash
`pio run -t upload`. If the board does not appear, hold BOOT while plugging in USB, then release.

## Verification status
- Pins in `include/config.h` (LCD, SD 4-bit, RGB LED, BOOT, backlight on IO48) are checked against the Waveshare ESP32-S3-LCD-1.47 schematic.
- The logging path (UART, buffer, SD, header check, Wi-Fi page) is tested on the board with a USB-serial adapter standing in for the FC and with a built-in self-test. It has not yet been tested with a real flight controller.
