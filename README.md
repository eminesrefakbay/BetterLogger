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
- A new file `bb_0001.bbl`, `bb_0002.bbl` … is opened when data arrives (the FC arms) and closed 3 s after the data stops.
- Files under 4 KB (line noise) are deleted automatically.
- Open the `.bbl` files in INAV Blackbox Explorer.
- **Settings:** hold BOOT 5 s. Click changes the value, hold 1 s goes to the next item, hold 3 s saves and exits. Items: FC baud rate (115200 to 2470000, default 1000000), close-file time, brightness, screen-off time (never, 30 s, 60 s, 2 min, 5 min; default 60 s). They are kept after power off. Match the baud to INAV Ports tab (UART6 blackbox).
- Hold BOOT for about 1 s and release to start or stop Wi-Fi (`BBLOG` / `blackbox123`, page `192.168.4.1`) to download or delete logs. Wi-Fi stops by itself when data arrives. Do not download while flying. The page also shows SD usage, a **Settings** form (baud rate, close-file time, brightness; saved and applied at once, not possible while logging), and a **Format SD card** link (two confirmations, erases everything, only works when not logging).
- Screen: state, file size, rate, buffer fill and peak, dropped bytes, SD errors. Dropped bytes must stay 0.

- **Screen sleep:** the backlight turns off after the set time without a BOOT press (default 60 s). Press BOOT once to wake it; that press does nothing else. Logging and the LED are not affected.

## LED
- red blinking: no SD card
- short dim-blue tick every 2 s: waiting for the FC
- green, flickering with received data: logging
- red and green alternating: logging, but bytes were dropped
- blue: Wi-Fi download, amber: settings menu

## Build and flash
`pio run -t upload`. If the board does not appear, hold BOOT while plugging in USB, then release.

## Verification status
- Pins in `include/config.h` (LCD, SD 4-bit, RGB LED, BOOT, backlight on IO48) are checked against the Waveshare ESP32-S3-LCD-1.47 schematic.
- The firmware compiles, but it has not been run on the hardware. Check on first run: the SD mounts in 4-bit, and the screen colors, inversion and position are right (see the comments in `src/lgfx_cfg.h`).
