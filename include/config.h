#pragma once
// 1 = the 1.47" ST7789 screen is fitted (status screen, BOOT menu, screen sleep).
// 0 = no screen: the LED and the Wi-Fi page are the interface (all settings are on the web page).
#define HAS_DISPLAY    0

// ---- Flight controller link -------------------------------------------
// FC UART6 TX  ->  PIN_FC_RX   (and common GND). Change if you wire elsewhere.
#define PIN_FC_RX      1
#define PIN_FC_TX      -1          // not used (logger only listens)
#define UART_FIFO_FULL 32          // raise the UART interrupt at this many of 128 FIFO bytes (Arduino default 120 leaves only ~40 us at 2 Mbaud)
// FC baud rate, idle-close time and brightness are set on the device (hold BOOT 5 s).

// ---- SD card (4-bit SDMMC), from the Waveshare schematic ----------------
#define PIN_SD_CLK     14
#define PIN_SD_CMD     15
#define PIN_SD_D0      16
#define PIN_SD_D1      18
#define PIN_SD_D2      17
#define PIN_SD_D3      21

// ---- LCD (SPI, ST7789 172x320) -----------------------------------------
#define PIN_LCD_CLK    40
#define PIN_LCD_MOSI   45
#define PIN_LCD_DC     41
#define PIN_LCD_CS     42
#define PIN_LCD_RST    39
#define PIN_LCD_BL     48

#define PIN_LED        38          // WS2812 RGB LED
#define LED_LEVEL      255         // LED brightness 0-255
#define PIN_BOOT       0           // BOOT button, active low

// ---- Logging ------------------------------------------------------------
#define RING_BYTES      (1024UL * 1024UL)   // buffer in PSRAM (~10 s at 100 kB/s)
#define CHUNK_BYTES     16384UL             // SD write size
#define MIN_START_BYTES 64UL                // ignore line noise below this
#define MIN_KEEP_BYTES  4096UL              // files smaller than this are deleted
#define AUTODEL_FREE_MB 512UL              // "delete oldest" setting: keep at least this much free space (about 40 min at 200 kB/s)

// ---- Wi-Fi download (hold BOOT) ------------------------------------------
#define WIFI_SSID       "BBLOG"
#define WIFI_PASS       "blackbox123"
