# BetterLogger: blackbox logger for INAV and Betaflight

A small logger that records the blackbox serial stream of a flight controller (FC) to an SD card. It runs on a **Waveshare ESP32-S3-LCD-1.47** board. The screen is optional; the default build has no screen and uses the RGB LED and a Wi-Fi page instead.

- Works with **INAV** and **Betaflight** blackbox logs (it recognises the log header).
- Logs at up to about 200 kB/s (2 Mbaud). A 1 MB buffer rides out SD card stalls.
- A new numbered file for every flight, named after the craft: `bb_0007_MyQuad.bbl`.
- Download, rename, delete, settings and firmware update from a Wi-Fi page. No cable needed.
- Open the files in the Blackbox Explorer for your firmware.

## What you need
- The Waveshare ESP32-S3-LCD-1.47 board and a microSD card (FAT32; 8 to 32 GB is plenty).
- An FC with a free UART, three wires (TX, GND, 5 V) and the INAV or Betaflight configurator.

## Wiring

| Logger board | Flight controller |
|---|---|
| **IO1** (RX) | blackbox UART **TX** |
| **GND** | **GND** |
| **5V** | **5V** |

```
 FC UART TX ───────────► IO1   ┐
 FC GND     ───────────► GND   ├ logger board
 FC 5V      ───────────► 5V    ┘   (+ microSD card in the slot)
```

- The logger only listens. Its TX pin is not used, so it can never disturb the FC.
- Do not plug the board's USB-C into a PC while it is also powered from the FC 5 V, unless you add a diode. Both would feed the 5 V rail.
- All pins are in [include/config.h](include/config.h) and match the Waveshare schematic.

## Set up the FC

The logger and the FC must use the **same baud rate**. Higher is better; the logger default is 1,000,000.

| Baud | Max throughput | Good for |
|---|---|---|
| 1,000,000 | about 100 kB/s | 1/2 or 1/4 logging at modest loop rates |
| 2,000,000 | about 200 kB/s | 1/2 at 2 kHz (1 kHz logging) with a normal field set |
| 2,470,000 | about 247 kB/s | the heaviest setups (not yet tested here) |

Typical 1 kHz logging is 60 to 150 kB/s, depending on the fields. If the FC wants to send more than the link carries, the FC drops frames itself; the logger cannot fix that.

**INAV**
1. Ports tab: on the UART you wired, enable **Blackbox** and pick the baud rate.
2. Blackbox tab: set the device to **Serial port** and choose the logging rate (for example 1/2).
3. Save and reboot the FC.

**Betaflight**
1. Ports tab: on the UART you wired, enable **Blackbox** and pick the baud rate.
2. Configuration/Blackbox tab: set the logging device to **Serial port** and choose the rate.
3. Save and reboot the FC.

Then set the same baud rate on the logger (see *Settings*).

## Using it

1. Insert the SD card and power the logger from the FC.
2. Arm and fly. A log starts when the FC sends its blackbox header (at arming) and ends when data has stopped for 3 seconds.
3. After landing, hold BOOT for about 1 s to start Wi-Fi and download the logs.

Notes:
- Streams that do not start with a blackbox header (line noise, wrong baud rate) never create a file. This is the **Header check** setting.
- Files under 4 KB are deleted automatically (not a real log).
- The craft name and firmware version come from the log header and appear in the file name and on the Wi-Fi page.
- Wi-Fi turns itself off the moment data arrives, so it can never get in the way of a flight.

### The LED

| LED | Meaning |
|---|---|
| Red, blinking | No SD card (or the card could not be read) |
| Short dim-blue tick every 2 s | Waiting for the FC |
| **Green, flickering** | **Logging** (flickers with received data) |
| Red and green alternating | Logging, but bytes were dropped (SD card too slow) |
| Purple and green alternating | Logging, but the UART reported errors (wiring, ground, baud) |
| Amber, fast blink | Data arrives but there is no blackbox header (wrong baud rate? wrong port setting?) |
| Blue, steady | Wi-Fi is on |
| White flash | Wi-Fi name and password reset to the defaults |

### The BOOT button
- **Hold about 1 s, release:** Wi-Fi on or off (only when not logging and the SD card works).
- **Hold 10 s:** reset the Wi-Fi name and password to the defaults (LED flashes white).

### The Wi-Fi page
Hold BOOT about 1 s, join the network **BBLOG** (password **blackbox123**) and open **http://192.168.4.1**. The page has:

- **Storage:** SD card usage.
- **Last session:** dropped bytes, UART errors, peak buffer fill, craft name, firmware.
- **Logs:** newest first. Download, Rename (keeps the number), tick several and Delete selected.
- **Settings:** see below. Saved immediately; not possible while logging.
- **Firmware:** upload a new firmware `.bin` (progress bar, then the logger restarts).
- **Danger zone:** format the SD card (asks twice, erases everything).

### Settings (all on the Wi-Fi page, kept after power off)

| Setting | Options | Default |
|---|---|---|
| FC baud rate | 115,200 to 2,470,000 | 1,000,000 |
| Close file after no data | 2, 3, 5, 10 s | 3 s |
| Flush to SD card every | 2 s, 1 s, 0.5 s | 2 s |
| When the card is nearly full | Keep all logs, or delete the oldest logs under 512 MB free | Keep all |
| Header check | On, Off | On |
| Wi-Fi name and password | name 1 to 31 characters, password 8 to 63 | BBLOG / blackbox123 |

A new Wi-Fi name or password applies the next time Wi-Fi starts. Flushing more often loses less data if power is cut in a crash, at a small cost in SD speed. "Delete oldest" only removes the logger's own `bb_*.bbl` files.

## Troubleshooting

| Problem | What to check |
|---|---|
| LED blinks red | Card missing, loose or not FAT32. Reseat it; the Format button on the Wi-Fi page makes a fresh FAT card. |
| LED blinks amber and no file appears | Baud rate differs from the FC, or the FC UART is not set to Blackbox/Serial. Check both sides. |
| Purple and green alternating | UART errors: check the GND wire, the FC TX wire, and that the baud rates match. Short, clean wires. |
| Red and green alternating | Bytes were dropped: the SD card is too slow. Use a good A1/A2 or Class 10 card, or lower the FC logging rate. |
| Wi-Fi will not start | It only starts when not logging and the SD card works. Wait 4 s after the last data. |
| Forgot the Wi-Fi password | Hold BOOT for 10 s (white flash). Defaults return. |
| Log looks short or glitchy in Blackbox Explorer | Check the Last session card for dropped bytes and UART errors, and look at the FC side (it may drop frames at too high a rate). |
| Wi-Fi update fails | USB flashing always works (see below). |

## Build and flash

Requires [PlatformIO](https://platformio.org/).

```
pio run -t upload
```

If the board does not appear as a serial port, hold BOOT while plugging in USB, then release. The firmware file for Wi-Fi updates is `.pio/build/bblog/firmware.bin`.

Other settings in `include/config.h`:
- `HAS_DISPLAY`: `0` (default) for no screen; `1` if the ST7789 screen is fitted (status screen, brightness and screen-off settings on the Wi-Fi page).
- `LED_LEVEL`, `RING_BYTES`, `AUTODEL_FREE_MB`, `UART_FIFO_FULL` and the pin numbers.

Build environments: `bblog` (normal), `debug` (prints header, file and UART-error events over USB serial), `selftest` (see below).

## Testing without a flight controller

**Self-test (needs only the board):** `pio run -e selftest -t upload`. The board generates a known byte pattern at 200 kB/s into its own buffer, writes it to the SD card, reads it back and compares every byte. Results are printed on the USB serial port (115200 baud). It also tests the auto-delete logic. The result line is `SELFTEST PASS` or `SELFTEST FAIL`.

**FC simulator (needs a USB-serial adapter):** wire the adapter's TX to IO1 and GND to GND (3.3 V logic, do not connect VCC), then:

```
python tools/fc_sim.py send --port COM9 --baud 2000000 --header inav --craft MyQuad --seconds 60
python tools/fc_sim.py verify bb_0001_MyQuad.bbl
```

`send` streams a header and a known pattern through the real UART. `verify` checks a downloaded log byte for byte. Other options: `--header betaflight|none`, `--rate-kbps`, `--noise`. Needs `pip install pyserial`.

## What has been tested

On the real board, with an FT232RL adapter standing in for the FC and with the self-test:
- 20 minutes at 100 kB/s and 10 minutes at 200 kB/s through the buffer and SD card: no dropped bytes, byte-for-byte match.
- UART input at 1 Mbaud and 2 Mbaud (about 146 to 149 kB/s, the most the adapter delivers): files match exactly, also with Wi-Fi on at the start.
- INAV and Betaflight style headers, craft names, junk before the header, streams without a header, numbering after reboots, rename, delete, format and Wi-Fi firmware update.

Not tested yet: a real flight controller in flight, 2,470,000 baud, and SD card removal during logging.
