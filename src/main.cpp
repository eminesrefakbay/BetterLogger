// FC blackbox logger: UART in -> 1 MB PSRAM ring -> 16 KB aligned writes to SD (4-bit SDMMC).
#include <Arduino.h>
#define protected public          // SD_MMC keeps its sdmmc_card_t* protected; needed for formatting
#include <SD_MMC.h>
#undef protected
#include <ff.h>
#include <diskio_sdmmc.h>
#include <WiFi.h>
#include <WebServer.h>
#include <atomic>
#include <vector>
#include <driver/gpio.h>
#include <Preferences.h>
#include <Update.h>
#include "config.h"
#if HAS_DISPLAY
#include "lgfx_cfg.h"
#endif

#ifdef BBDEBUG
#define DBG(...) Serial.printf(__VA_ARGS__)
#else
#define DBG(...) ((void)0)
#endif

#if HAS_DISPLAY
static LGFX lcd;
static LGFX_Sprite spr(&lcd);
#else
static struct { void setBrightness(uint8_t) {} } lcd;   // no screen fitted: the LED and the Wi-Fi page are the interface
#endif
static WebServer server(80);

// ---- shared state ----------------------------------------------------------
static uint8_t* ring = nullptr;
static std::atomic<uint32_t> head{0}, tail{0};          // indices in [0, RING_BYTES)
static std::atomic<uint32_t> dropped{0};                // bytes lost to a full ring
static std::atomic<uint32_t> rxTotal{0};                // wraps, only deltas are used
static std::atomic<uint32_t> lastRxMs{0};
static std::atomic<uint32_t> maxFillPct{0};
static std::atomic<uint32_t> fileBytes{0};
static std::atomic<uint32_t> sdErrors{0};
static std::atomic<uint32_t> uartErrs{0};              // FIFO overflow / driver buffer full / framing / parity
static std::atomic<uint32_t> uartOvf{0};               // part of uartErrs: bytes lost before we could read them
static std::atomic<bool> sdOk{false};
static std::atomic<bool> logging{false};
static std::atomic<bool> formatting{false};            // SD format in progress: writer stays off the card
static std::atomic<bool> rescanIdx{false};             // writer must recompute the next file number
static char fileName[56] = "";
static char craftName[20] = "";                        // from the log header ("H Craft name:")
static char fwInfo[28] = "";                           // from the log header ("H Firmware revision:"), e.g. "INAV 7.1.2"
static std::atomic<bool> headerCheck{true};            // only start a log when the stream begins with a blackbox header
static uint64_t cardMB = 0;

// ---- settings (kept in flash, changed on the Wi-Fi page) ----------------
static Preferences prefs;
static const uint32_t BAUDS[] = {115200, 230400, 250000, 460800, 921600, 1000000, 1500000, 2000000, 2470000};
static const uint32_t IDLES[] = {2000, 3000, 5000, 10000};          // ms without data -> close file
static const uint8_t  BRIGHTS[] = {40, 100, 160, 255};
#define NB (sizeof(BAUDS) / sizeof(BAUDS[0]))
#define NI (sizeof(IDLES) / sizeof(IDLES[0]))
#define NL (sizeof(BRIGHTS) / sizeof(BRIGHTS[0]))
static const uint32_t SLEEPS[] = {0, 30000, 60000, 120000, 300000};  // screen off after (ms), 0 = never
#define NS (sizeof(SLEEPS) / sizeof(SLEEPS[0]))
static const uint32_t FLUSHES[] = {2000, 1000, 500};                 // ms between flushes to the SD card
#define NF (sizeof(FLUSHES) / sizeof(FLUSHES[0]))
static uint8_t iFlush = 0;
static std::atomic<uint32_t> flushMs{2000};
static String wifiSsid = WIFI_SSID, wifiPass = WIFI_PASS;           // Wi-Fi access point name and password (changed on the page)
static uint32_t ledOverrideUntil = 0;                                 // white flash feedback
static std::atomic<bool> autoDelete{false};                          // delete the oldest logs when the card is nearly full
static std::atomic<uint32_t> autoDeleted{0};                         // logs removed that way since boot
static uint64_t autoDelFreeBytes = (uint64_t)AUTODEL_FREE_MB * 1048576ULL;
static uint8_t iBaud = 5, iIdle = 1, iBright = 2, iSleep = 2;       // indices into the tables
static bool screenOff = false;                                       // backlight off, BOOT wakes it
static uint32_t lastActivity = 0;
static std::atomic<uint32_t> idleCloseMs{3000};

static void settingsLoad() {
  prefs.begin("bblog", false);
  iBaud = prefs.getUChar("baud", 5);   if (iBaud >= NB) iBaud = 5;
  iIdle = prefs.getUChar("idle", 1);   if (iIdle >= NI) iIdle = 1;
  iBright = prefs.getUChar("bright", 2); if (iBright >= NL) iBright = 2;
  iSleep = prefs.getUChar("sleep", 2);   if (iSleep >= NS) iSleep = 2;
  headerCheck = prefs.getUChar("hdr", 1) != 0;
  iFlush = prefs.getUChar("flush", 0);   if (iFlush >= NF) iFlush = 0;
  flushMs = FLUSHES[iFlush];
  autoDelete = prefs.getUChar("autodel", 0) != 0;
  wifiSsid = prefs.getString("ssid", WIFI_SSID);
  wifiPass = prefs.getString("wpass", WIFI_PASS);
  if (wifiSsid.length() < 1 || wifiSsid.length() > 31 || wifiPass.length() < 8 || wifiPass.length() > 63) { wifiSsid = WIFI_SSID; wifiPass = WIFI_PASS; }
  idleCloseMs = IDLES[iIdle];
}
static void settingsSave() {
  prefs.putUChar("baud", iBaud);
  prefs.putUChar("idle", iIdle);
  prefs.putUChar("bright", iBright);
  prefs.putUChar("sleep", iSleep);
  prefs.putUChar("hdr", headerCheck.load() ? 1 : 0);
  prefs.putUChar("flush", iFlush);
  prefs.putUChar("autodel", autoDelete.load() ? 1 : 0);
  prefs.putString("ssid", wifiSsid);
  prefs.putString("wpass", wifiPass);
}

static inline uint32_t ringFill() {
  uint32_t h = head.load(std::memory_order_acquire);
  uint32_t t = tail.load(std::memory_order_acquire);
  return (h + RING_BYTES - t) % RING_BYTES;
}

// ---- SD ---------------------------------------------------------------------
static bool sdMount() {
  SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0, PIN_SD_D1, PIN_SD_D2, PIN_SD_D3);
  bool ok = SD_MMC.begin("/sdcard", false, false, SDMMC_FREQ_HIGHSPEED);   // 4-bit
  if (!ok) {
    SD_MMC.end();
    SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0, PIN_SD_D1, PIN_SD_D2, PIN_SD_D3);
    ok = SD_MMC.begin("/sdcard", true, false, SDMMC_FREQ_DEFAULT);        // 1-bit fallback
  }
  if (!ok || SD_MMC.cardType() == CARD_NONE) return false;
  cardMB = SD_MMC.cardSize() / (1024ULL * 1024ULL);
  return true;
}

static uint32_t scanNextIndex() {
  uint32_t mx = 0;
  File root = SD_MMC.open("/");
  if (!root) return 1;
  for (File f = root.openNextFile(); f; f = root.openNextFile()) {
    const char* p = strstr(f.name(), "bb_");
    if (p) { uint32_t n = (uint32_t)atol(p + 3); if (n > mx) mx = n; }
  }
  root.close();
  return mx + 1;
}

// ---- ring producer (UART reader, or the self-test generator) ---------------------------
static void pushBytes(const uint8_t* tmp, size_t k) {
  if (millis() - lastRxMs.load() > idleCloseMs.load()) {   // first data after a pause: new session
    dropped.store(0);
    maxFillPct.store(0);
    uartErrs.store(0);
    uartOvf.store(0);
  }
  uint32_t h = head.load(std::memory_order_relaxed);
  uint32_t t = tail.load(std::memory_order_acquire);
  uint32_t fill = (h + RING_BYTES - t) % RING_BYTES;
  uint32_t freeB = RING_BYTES - 1 - fill;
  size_t n = k;
  if (n > freeB) { dropped += (uint32_t)(n - freeB); n = freeB; }
  if (n) {
    size_t first = RING_BYTES - h; if (first > n) first = n;
    memcpy(ring + h, tmp, first);
    if (n > first) memcpy(ring, tmp + first, n - first);
    head.store((h + n) % RING_BYTES, std::memory_order_release);
    uint32_t pct = (uint32_t)(((uint64_t)(fill + n) * 100) / RING_BYTES);
    if (pct > maxFillPct.load()) maxFillPct.store(pct);
  }
  rxTotal += (uint32_t)k;
  lastRxMs.store(millis());
}

// ---- UART reader (core 1, high priority) ---------------------------------------
static void readerTask(void*) {
  static uint8_t tmp[1024];
  for (;;) {
    int avail = Serial1.available();
    while (avail > 0) {
      size_t k = avail > (int)sizeof(tmp) ? sizeof(tmp) : (size_t)avail;
      k = Serial1.readBytes(tmp, k);
      if (k == 0) break;
      pushBytes(tmp, k);
      avail = Serial1.available();
    }
    vTaskDelay(1);
  }
}

// ---- blackbox header (INAV and Betaflight logs both start with "H ..." text lines) ----------
static const char HDR_MARK[] = "H Product:Blackbox flight data recorder";
#define HDR_LEN ((uint32_t)(sizeof(HDR_MARK) - 1))
#define HDR_WIN 6144UL                                  // how much of the stream is searched for the header

static void ringPeek(uint8_t* dst, uint32_t n) {         // copy from the read position without consuming
  uint32_t t = tail.load(std::memory_order_relaxed);
  uint32_t first = RING_BYTES - t; if (first > n) first = n;
  memcpy(dst, ring + t, first);
  if (n > first) memcpy(dst + first, ring, n - first);
}

// Value of header line `key` (e.g. "H Craft name:"). True once the whole line has arrived.
static bool headerField(const uint8_t* b, uint32_t n, const char* key, char* out, size_t outLen) {
  size_t kl = strlen(key);
  const uint8_t* p = b;
  uint32_t left = n;
  while (left >= kl) {
    const uint8_t* m = (const uint8_t*)memmem(p, left, key, kl);
    if (!m) return false;
    if (m == b || m[-1] == '\n') {
      const uint8_t* v = m + kl;
      const uint8_t* e = (const uint8_t*)memchr(v, '\n', (b + n) - v);
      if (!e) return false;                              // line not complete yet
      size_t o = 0;
      for (const uint8_t* c = v; c < e && o + 1 < outLen; c++)
        if (*c >= 32 && *c < 127) out[o++] = (char)*c;   // printable ASCII only
      out[o] = 0;
      return true;
    }
    left -= (uint32_t)(m + 1 - p);
    p = m + 1;
  }
  return false;
}

// ---- SD writer (core 0) ------------------------------------------------------------
static bool writeChunk(File& f, uint8_t* stage, uint32_t len) {
  uint32_t t = tail.load(std::memory_order_relaxed);
  uint32_t first = RING_BYTES - t; if (first > len) first = len;
  memcpy(stage, ring + t, first);
  if (len > first) memcpy(stage + first, ring, len - first);
  if (f.write(stage, len) != len) return false;
  tail.store((t + len) % RING_BYTES, std::memory_order_release);
  fileBytes += len;
  return true;
}

// Delete the lowest-numbered log (bb_NNNN*.bbl with NNNN >= minIdx). False if there is none.
static bool deleteOldest(uint32_t minIdx) {
  uint32_t best = 0xFFFFFFFFu;
  char name[64] = "";
  File root = SD_MMC.open("/");
  if (!root) return false;
  for (File f = root.openNextFile(); f; f = root.openNextFile()) {
    const char* nm = f.name();
    const char* p = strrchr(nm, '/'); p = p ? p + 1 : nm;
    if (strncmp(p, "bb_", 3) == 0 && strstr(p, ".bbl")) {
      uint32_t n = (uint32_t)atol(p + 3);
      if (n >= minIdx && n < best) { best = n; snprintf(name, sizeof(name), "/%s", p); }
    }
  }
  root.close();
  if (best == 0xFFFFFFFFu) return false;
  DBG("auto-delete %s\n", name);
  return SD_MMC.remove(name);
}

// Make room before a new log is opened: delete the oldest logs until enough space is free.
static void ensureSpace(uint32_t minIdx) {
  for (int i = 0; i < 200; i++) {
    uint64_t freeB = SD_MMC.totalBytes() - SD_MMC.usedBytes();
    if (freeB >= autoDelFreeBytes) return;
    if (!deleteOldest(minIdx)) return;
    autoDeleted++;
  }
}

static void writerTask(void*) {
  uint8_t* stage = (uint8_t*)heap_caps_malloc(CHUNK_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  File f;
  bool open = false, dirty = false;
  uint32_t nextIdx = 1, lastFlush = 0, lastTry = 0;
  if (sdOk) nextIdx = scanNextIndex();     // card was mounted in setup(): continue the numbering after a reboot
  // After an SD error the rest of that stream has no blackbox header, so a file started
  // from it would be unreadable. Discard data until the FC stream pauses (next arm).
  bool needGap = false;
  uint32_t hdrSeen = 0;                    // when the header start was first seen

  for (;;) {
    if (!sdOk) {
      if (millis() - lastTry > 2000) {
        lastTry = millis();
        SD_MMC.end();
        if (sdMount()) { nextIdx = scanNextIndex(); sdOk = true; }
      }
      vTaskDelay(100);
      continue;
    }

    uint32_t avail = ringFill();

    if (!open && (formatting || rescanIdx)) {
      if (!formatting) { nextIdx = scanNextIndex(); rescanIdx = false; }
      vTaskDelay(20);
      continue;
    }

    if (!open) {
      if (needGap) {
        tail.store(head.load(std::memory_order_acquire), std::memory_order_release);
        if (millis() - lastRxMs.load() > idleCloseMs.load()) needGap = false;
        else vTaskDelay(10);
        continue;
      }
      char tag[20] = "";                                 // craft name for the file name
      bool go = false;
      if (headerCheck.load()) {
        if (avail >= HDR_LEN) {
          uint32_t n = avail < HDR_WIN ? avail : HDR_WIN;
          ringPeek(stage, n);
          const uint8_t* m = (const uint8_t*)memmem(stage, n, HDR_MARK, HDR_LEN);
          uint32_t t = tail.load(std::memory_order_relaxed);
          if (!m) {                                      // no header here: drop it, keep a possible partial marker
            DBG("hdr: no marker, dropping %lu B\n", (unsigned long)(n - (HDR_LEN - 1)));
            tail.store((t + n - (HDR_LEN - 1)) % RING_BYTES, std::memory_order_release);
            hdrSeen = 0;
            vTaskDelay(1);
            continue;
          }
          if (m != stage) {                              // noise before the header: drop it
            DBG("hdr: dropping %lu B before marker\n", (unsigned long)(m - stage));
            tail.store((t + (uint32_t)(m - stage)) % RING_BYTES, std::memory_order_release);
            hdrSeen = 0;
            continue;
          }
          if (!hdrSeen) { hdrSeen = millis(); if (!hdrSeen) hdrSeen = 1; }   // never ahead of millis(), or the timeout test wraps
          bool craftDone = headerField(stage, n, "H Craft name:", craftName, sizeof(craftName));
          if (!headerField(stage, n, "H Firmware revision:", fwInfo, sizeof(fwInfo))) fwInfo[0] = 0;
          char* c = strstr(fwInfo, " (");                // "INAV 7.1.2 (abc1234) BOARD" -> "INAV 7.1.2"
          if (c) *c = 0;
          if (!craftDone) craftName[0] = 0;
          go = craftDone || millis() - hdrSeen > 1500 || n >= HDR_WIN;
          if (go) DBG("hdr: ready craft='%s' fw='%s' done=%d n=%lu\n", craftName, fwInfo, (int)craftDone, (unsigned long)n);
        }
      } else {
        craftName[0] = 0; fwInfo[0] = 0;
        go = avail >= MIN_START_BYTES;
      }
      if (!go) { vTaskDelay(10); continue; }
      hdrSeen = 0;
      {
        size_t o = 0;                                    // file-name-safe craft name
        for (const char* c = craftName; *c && o < 16; c++) {
          if (isalnum((unsigned char)*c) || *c == '-' || *c == '_') tag[o++] = *c;
          else if (*c == ' ' && o && tag[o - 1] != '_') tag[o++] = '_';
        }
        while (o && tag[o - 1] == '_') o--;
        tag[o] = 0;
      }
      if (autoDelete.load()) ensureSpace(0);
      {
        do {                                              // never overwrite an existing log
          if (tag[0]) snprintf(fileName, sizeof(fileName), "/bb_%04lu_%s.bbl", (unsigned long)nextIdx, tag);
          else snprintf(fileName, sizeof(fileName), "/bb_%04lu.bbl", (unsigned long)nextIdx);
        } while (SD_MMC.exists(fileName) && ++nextIdx);
        f = SD_MMC.open(fileName, FILE_WRITE);
        if (!f) {
          sdErrors++; sdOk = false;
          if (dropped.load() > 0) needGap = true;      // stream start already lost
          continue;
        }
        nextIdx++;
        DBG("open %s\n", fileName);
        fileBytes = 0;
        dirty = false;
        open = true;
        logging = true;
        lastFlush = millis();
      }
      continue;
    }

    uint32_t want = CHUNK_BYTES - (fileBytes.load() % CHUNK_BYTES);   // after a partial write, realign to 16 KB
    if (avail >= want) {
      if (!writeChunk(f, stage, want)) {
        sdErrors++; f.close(); open = false; logging = false; sdOk = false; needGap = true;
        continue;
      }
      dirty = true;
      if (millis() - lastFlush > flushMs.load()) { f.flush(); lastFlush = millis(); dirty = false; }
      continue;                       // keep draining without sleeping
    }
    if ((avail > 0 || dirty) && millis() - lastFlush > flushMs.load()) {   // flush what we have, even a partial chunk
      if (avail > 0 && !writeChunk(f, stage, avail)) {
        sdErrors++; f.close(); open = false; logging = false; sdOk = false; needGap = true;
        continue;
      }
      f.flush(); lastFlush = millis(); dirty = false;
      continue;
    }

    if (millis() - lastRxMs.load() > idleCloseMs.load()) {
      bool good = true;
      while ((avail = ringFill()) > 0) {
        uint32_t n = avail > CHUNK_BYTES ? CHUNK_BYTES : avail;
        if (!writeChunk(f, stage, n)) { good = false; break; }
      }
      f.flush();
      uint32_t sz = fileBytes.load();
      DBG("close %s size %lu good=%d\n", fileName, (unsigned long)sz, (int)good);
      f.close();
      open = false;
      logging = false;
      if (!good) { sdErrors++; sdOk = false; needGap = true; }
      else if (sz < MIN_KEEP_BYTES) SD_MMC.remove(fileName);   // line noise, not a log
      continue;
    }
    vTaskDelay(5);
  }
}

#ifdef SELFTEST
// Feeds SELFTEST_BYTES of a known pattern at ~100 kB/s, then reads the file back and checks it.
#ifndef SELFTEST_CHUNK
#define SELFTEST_CHUNK 2000            // bytes per 10 ms: 2000 = 200 kB/s
#endif
#ifndef SELFTEST_BYTES
#define SELFTEST_BYTES 120000000UL      // 10 min at 200 kB/s
#endif
static inline uint8_t patt(uint32_t i) { return (uint8_t)(i * 31u + (i >> 8) * 7u + 5u); }
// Auto-delete: three 8 MB dummy logs (numbers 901-903, so real logs are never touched), then ask for
// 12 MB more free space than there is now: the two oldest dummies must go, the newest must stay.
static bool selftestAutoDelete() {
  static uint8_t z[4096];
  const char* names[3] = {"/bb_0901.bbl", "/bb_0902.bbl", "/bb_0903.bbl"};
  for (int i = 0; i < 3; i++) {
    File f = SD_MMC.open(names[i], FILE_WRITE);
    if (!f) { Serial.println("autodelete: cannot create dummy"); return false; }
    for (int k = 0; k < 2048; k++) f.write(z, sizeof(z));
    f.close();
  }
  uint64_t freeNow = SD_MMC.totalBytes() - SD_MMC.usedBytes();
  uint64_t saved = autoDelFreeBytes;
  autoDelFreeBytes = freeNow + 12ULL * 1048576ULL;
  uint32_t before = autoDeleted.load();
  ensureSpace(901);
  autoDelFreeBytes = saved;
  bool ok = !SD_MMC.exists(names[0]) && !SD_MMC.exists(names[1]) && SD_MMC.exists(names[2]) &&
            autoDeleted.load() - before == 2;
  Serial.printf("autodelete: removed %lu (expected 2), 0901 gone=%d 0902 gone=%d 0903 kept=%d\n",
                (unsigned long)(autoDeleted.load() - before), !SD_MMC.exists(names[0]), !SD_MMC.exists(names[1]), SD_MMC.exists(names[2]));
  SD_MMC.remove(names[0]); SD_MMC.remove(names[1]); SD_MMC.remove(names[2]);
  Serial.println(ok ? "AUTODELETE PASS" : "AUTODELETE FAIL");
  return ok;
}

static void selftestTask(void*) {
  vTaskDelay(4000);
  Serial.println("SELFTEST start");
  selftestAutoDelete();
  static uint8_t buf[SELFTEST_CHUNK];
  uint32_t sent = 0;
  uint32_t t0 = millis();
  while (sent < SELFTEST_BYTES) {
    for (int i = 0; i < SELFTEST_CHUNK; i++) buf[i] = patt(sent + i);
    pushBytes(buf, SELFTEST_CHUNK);
    sent += SELFTEST_CHUNK;
    vTaskDelay(10);
    if (sent % 6000000 == 0) Serial.printf("  %lu s: sent %lu, peak %lu%%, dropped %lu, file %lu B, sdErr %lu\n",
                                           (unsigned long)((millis() - t0) / 1000), (unsigned long)sent,
                                           (unsigned long)maxFillPct.load(), (unsigned long)dropped.load(),
                                           (unsigned long)fileBytes.load(), (unsigned long)sdErrors.load());
  }
  Serial.printf("sent %lu bytes in %lu ms, dropped %lu\n", (unsigned long)sent, (unsigned long)(millis() - t0),
                (unsigned long)dropped.load());
  Serial.printf("uart errors %lu\n", (unsigned long)uartErrs.load());
  while (logging || millis() - lastRxMs.load() < idleCloseMs.load() + 1500) vTaskDelay(100);
  Serial.printf("file %s written %lu B, sdErrors %lu\n", fileName, (unsigned long)fileBytes.load(), (unsigned long)sdErrors.load());
  File f = SD_MMC.open(fileName, FILE_READ);
  if (!f) { Serial.println("SELFTEST FAIL: cannot open file"); vTaskDelete(nullptr); }
  uint32_t size = f.size(), bad = 0, pos = 0, firstBad = 0xFFFFFFFF;
  static uint8_t rb[4096];
  while (f.available()) {
    int n = f.read(rb, sizeof(rb));
    if (n <= 0) break;
    for (int i = 0; i < n; i++, pos++) if (rb[i] != patt(pos)) { if (!bad) firstBad = pos; bad++; }
  }
  f.close();
  bool pass = size == SELFTEST_BYTES - dropped.load() && bad == 0 && dropped.load() == 0;
  Serial.printf("readback: size %lu (expected %lu), mismatches %lu (first at %lu)\n", (unsigned long)size,
                (unsigned long)SELFTEST_BYTES, (unsigned long)bad, (unsigned long)firstBad);
  if (pass) SD_MMC.remove(fileName);                    // keep the card clean
  Serial.println(pass ? "SELFTEST PASS" : "SELFTEST FAIL");
  vTaskDelete(nullptr);
}
#endif

// ---- Wi-Fi file download ------------------------------------------------------------
static bool wifiOn = false;

static bool nameOk(const String& n) {
  return n.startsWith("/bb_") && n.endsWith(".bbl") && n.indexOf("..") < 0 && n.length() < 40;
}

static const char PAGE_CSS[] PROGMEM = R"CSS(
:root{--bg:#0b0f17;--card:#131a26;--line:#223049;--fg:#e8eef8;--dim:#8a99b3;--acc:#4da3ff;--ok:#3ddc84;--bad:#ff5a4d}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.45 system-ui,Segoe UI,Roboto,sans-serif}
.w{max-width:680px;margin:0 auto;padding:16px}
h1{font-size:20px;margin:6px 0 2px}h1 small{color:var(--dim);font-weight:400;font-size:13px;margin-left:6px}
.card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:16px;margin:14px 0}
.card h2{margin:0 0 12px;font-size:12px;letter-spacing:.12em;text-transform:uppercase;color:var(--dim)}
.bar{height:10px;background:#1c2638;border-radius:6px;overflow:hidden}.bar i{display:block;height:100%;background:linear-gradient(90deg,var(--acc),#7fe0ff)}
.row{display:flex;align-items:center;gap:10px;padding:10px 0;border-top:1px solid var(--line)}.row:first-of-type{border-top:0}
.row b{flex:1;word-break:break-all}.row span{color:var(--dim);font-size:13px}
a.b,button{display:inline-block;background:#1d2a40;color:var(--fg);border:1px solid var(--line);border-radius:9px;padding:7px 12px;font:inherit;font-size:13px;text-decoration:none;cursor:pointer}
a.b:hover,button:hover{border-color:var(--acc)}a.d{color:var(--bad)}button.p{background:var(--acc);border-color:var(--acc);color:#04101f;font-weight:600;padding:9px 18px}
label{display:flex;justify-content:space-between;align-items:center;padding:8px 0;gap:12px}
input{background:#1d2a40;color:var(--fg);border:1px solid var(--line);border-radius:9px;padding:8px 10px;font:inherit;min-width:140px;max-width:60%}
select{background:#1d2a40;color:var(--fg);border:1px solid var(--line);border-radius:9px;padding:8px 10px;font:inherit;min-width:140px}
.dz{border-color:#4a2330}.dz h2{color:var(--bad)}.t{position:fixed;left:50%;bottom:20px;transform:translateX(-50%);background:var(--ok);color:#04140a;padding:9px 18px;border-radius:20px;font-weight:600}
.e{color:var(--dim);text-align:center;padding:14px 0}
input[type=checkbox]{width:18px;height:18px;accent-color:var(--acc)}.tb{display:flex;gap:10px;margin-top:12px}button.d{color:var(--bad)}
.pb{height:8px;background:#1c2638;border-radius:6px;overflow:hidden;margin-top:12px}.pb i{display:block;height:100%;width:0;background:var(--ok)}
)CSS";

static const char PAGE_JS[] PROGMEM = R"JS(
function selAll(){var c=document.querySelectorAll('#lf input[type=checkbox]');var on=!c[0]||!c[0].checked;c.forEach(function(x){x.checked=on})}
function ren(f){var n=prompt('New label for '+f.substring(1)+'\n(letters, digits, - and _ ; empty = no label)','');if(n===null)return;location='/mv?f='+encodeURIComponent(f)+'&to='+encodeURIComponent(n)}
function upd(e){e.preventDefault();var f=document.getElementById('fw').files[0];if(!f)return false;
if(f.name.slice(-4)!=='.bin'){alert('Choose the firmware .bin file');return false}
if(!confirm('Update firmware with '+f.name+'? The logger restarts afterwards.'))return false;
var x=new XMLHttpRequest(),p=document.getElementById('pg'),m=document.getElementById('um');
x.upload.onprogress=function(v){if(v.lengthComputable)p.style.width=(100*v.loaded/v.total)+'%'};
x.onload=function(){m.textContent=x.status==200?'Updated. The logger is restarting; reload this page in a few seconds.':'Failed: '+x.responseText};
x.onerror=function(){m.textContent='Connection lost (the logger may already be restarting).'};
var d=new FormData();d.append('fw',f);x.open('POST','/update');x.send(d);m.textContent='Uploading...';return false}
)JS";

static String fmtSize(uint64_t b) {
  char t[24];
  if (b >= 1073741824ULL) snprintf(t, sizeof(t), "%.2f GB", b / 1073741824.0);
  else if (b >= 1048576ULL) snprintf(t, sizeof(t), "%.1f MB", b / 1048576.0);
  else snprintf(t, sizeof(t), "%lu KB", (unsigned long)(b / 1024));
  return String(t);
}

static void hIndex() {
  String s;
  s.reserve(7000);
  s += F("<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><title>Blackbox Logger</title><style>");
  s += FPSTR(PAGE_CSS);
  s += F("</style><div class=w><h1>Blackbox Logger<small>INAV</small></h1>");

  // storage
  uint64_t tot = SD_MMC.totalBytes(), used = SD_MMC.usedBytes();
  int pct = tot ? (int)(used * 100 / tot) : 0;
  s += F("<div class=card><h2>Storage</h2><div class=bar><i style='width:");
  s += pct;
  s += F("%'></i></div><p style='margin:8px 0 0;color:var(--dim)'>");
  s += fmtSize(used) + " used of " + fmtSize(tot) + " (" + pct + "%)</p></div>";

  s += F("<div class=card><h2>Last session</h2>");
  s += "<div class=row><b>Logs auto-deleted (since boot)</b><span>" + String((unsigned long)autoDeleted.load()) + "</span></div>";
  s += "<div class=row><b>Firmware</b><span>" + String(fwInfo[0] ? fwInfo : "-") + "</span></div>";
  s += "<div class=row><b>Craft name</b><span>" + String(craftName[0] ? craftName : "-") + "</span></div>";
  s += "<div class=row><b>Dropped bytes</b><span>" + String((unsigned long)dropped.load()) + "</span></div>";
  s += "<div class=row><b>UART errors</b><span>" + String((unsigned long)uartErrs.load()) + " (" + String((unsigned long)uartOvf.load()) + " overflow)</span></div>";
  s += "<div class=row><b>Peak buffer fill</b><span>" + String((unsigned long)maxFillPct.load()) + "%</span></div>";
  s += "<div class=row><b>SD errors</b><span>" + String((unsigned long)sdErrors.load()) + "</span></div></div>";

  // logs, newest first
  std::vector<String> rows;
  File root = SD_MMC.open("/");
  if (root) {
    for (File f = root.openNextFile(); f; f = root.openNextFile()) {
      String n = f.name();
      if (!n.startsWith("/")) n = "/" + n;
      if (!nameOk(n)) continue;
      String r = "<div class=row><input type=checkbox name=f value='" + n + "'><b>" + n.substring(1) + "</b><span>" + fmtSize(f.size()) +
                 "</span><a class=b href='/dl?f=" + n + "'>Download</a><a class=b href='#' onclick=\"ren('" + n + "');return false\">Rename</a></div>";
      rows.push_back(r);
    }
    root.close();
  }
  s += F("<div class=card><h2>Logs</h2><form action=/rmsel id=lf>");
  if (rows.empty()) s += F("<div class=e>No logs yet</div>");
  for (int i = (int)rows.size() - 1; i >= 0; i--) s += rows[i];
  if (!rows.empty()) s += F("<div class=tb><button type=button onclick='selAll()'>Select all</button><button class=d onclick=\"return confirm('Delete the selected logs?')\">Delete selected</button></div>");
  s += F("</form></div>");

  // settings
  s += F("<div class=card><h2>Settings</h2><form action=/set><label>FC baud rate<select name=baud>");
  for (size_t i = 0; i < NB; i++) { s += "<option value=" + String(i) + (i == iBaud ? " selected>" : ">") + String((unsigned long)BAUDS[i]) + "</option>"; }
  s += F("</select></label><label>Close file after no data<select name=idle>");
  for (size_t i = 0; i < NI; i++) { s += "<option value=" + String(i) + (i == iIdle ? " selected>" : ">") + String((unsigned long)(IDLES[i] / 1000)) + " s</option>"; }
#if HAS_DISPLAY
  s += F("</select></label><label>Screen brightness<select name=bright>");
  for (size_t i = 0; i < NL; i++) { s += "<option value=" + String(i) + (i == iBright ? " selected>" : ">") + String((int)(BRIGHTS[i] * 100 / 255)) + "%</option>"; }
  s += F("</select></label><label>Screen off after<select name=sleep>");
  for (size_t i = 0; i < NS; i++) {
    String t = SLEEPS[i] == 0 ? String("Never") : (SLEEPS[i] < 60000 ? String((unsigned long)(SLEEPS[i] / 1000)) + " s" : String((unsigned long)(SLEEPS[i] / 60000)) + " min");
    s += "<option value=" + String(i) + (i == iSleep ? " selected>" : ">") + t + "</option>";
  }
#endif
  s += F("</select></label><label>Flush to SD card every<select name=flush>");
  for (size_t i = 0; i < NF; i++) { s += "<option value=" + String(i) + (i == iFlush ? " selected>" : ">") + (FLUSHES[i] >= 1000 ? String((unsigned long)(FLUSHES[i] / 1000)) + " s" : String("0.5 s")) + (i == 0 ? " (default)" : "") + "</option>"; }
  s += F("</select></label><label>When the card is nearly full<select name=autodel><option value=0");
  s += autoDelete ? "" : " selected";
  s += F(">Keep all logs</option><option value=1");
  s += autoDelete ? " selected" : "";
  s += ">Delete oldest logs (under " + String((unsigned long)AUTODEL_FREE_MB) + " MB free)</option>";
  s += F("</select></label><label>Header check (only log real blackbox streams)<select name=hdr><option value=1");
  s += headerCheck ? " selected" : "";
  s += F(">On</option><option value=0");
  s += headerCheck ? "" : " selected";
  s += F(">Off</option></select></label><label>Wi-Fi name<input name=ssid maxlength=31 value='");
  s += wifiSsid;
  s += F("'></label><label>Wi-Fi password (8 to 63 characters)<input name=wpass maxlength=63 value='");
  s += wifiPass;
  s += F("'></label><p style='margin:6px 0 0;color:var(--dim);font-size:13px'>A new name or password applies the next time you turn Wi-Fi on. Forgot it? Hold BOOT for 10 s: name and password go back to the defaults (white flash).</p><p style='margin:10px 0 0'><button class=p>Save settings</button></p></form></div>");

  // firmware update
  s += F("<div class=card><h2>Firmware</h2><p style='margin:0 0 10px;color:var(--dim)'>Built " __DATE__ " " __TIME__ "</p><form onsubmit='return upd(event)'><input type=file id=fw accept='.bin'> <button class=p>Update</button></form><div class=pb><i id=pg></i></div><p id=um style='margin:8px 0 0;color:var(--dim)'></p></div>");

  // danger zone
  s += F("<div class='card dz'><h2>Danger zone</h2><a class='b d' href='/format?ok=yes' onclick=\"return confirm('Erase ALL data on the SD card?') && confirm('Really format? This cannot be undone.')\">Format SD card</a></div>");
  if (server.hasArg("deleted")) s += "<div class=t id=t>Deleted " + String(server.arg("deleted").toInt()) + " log(s)</div><script>setTimeout(function(){document.getElementById('t').remove()},2500)</script>";
  if (server.hasArg("renamed")) s += F("<div class=t id=t>Renamed</div><script>setTimeout(function(){document.getElementById('t').remove()},2500)</script>");
  if (server.hasArg("err")) s += F("<div class=t id=t style='background:var(--bad)'>That value is not possible (Wi-Fi password needs 8+ characters)</div><script>setTimeout(function(){document.getElementById('t').remove()},3500)</script>");
  s += F("<script>"); s += FPSTR(PAGE_JS); s += F("</script>");
  if (server.hasArg("saved")) s += F("<div class=t id=t>Saved</div><script>setTimeout(function(){document.getElementById('t').remove()},2500)</script>");
  s += F("</div>");
  server.send(200, "text/html", s);
}

static void hSet() {
  if (!logging) {
    long b = server.arg("baud").toInt(), i = server.arg("idle").toInt(), l = server.arg("bright").toInt();
    if (b >= 0 && b < (long)NB) iBaud = b;
    if (i >= 0 && i < (long)NI) iIdle = i;
    if (l >= 0 && l < (long)NL) iBright = l;
    if (server.hasArg("hdr")) headerCheck = server.arg("hdr") == "1";
    long fl = server.arg("flush").toInt();
    if (server.hasArg("flush") && fl >= 0 && fl < (long)NF) { iFlush = fl; flushMs = FLUSHES[iFlush]; }
    if (server.hasArg("autodel")) autoDelete = server.arg("autodel") == "1";
    bool bad = false;
    if (server.hasArg("ssid")) {
      String v = server.arg("ssid"); v.trim();
      bool printable = true;
      for (size_t i = 0; i < v.length(); i++) if ((uint8_t)v[i] < 32 || (uint8_t)v[i] > 126) printable = false;
      if (v.length() >= 1 && v.length() <= 31 && printable) wifiSsid = v; else bad = true;
    }
    if (server.hasArg("wpass")) {
      String v = server.arg("wpass");
      bool printable = true;
      for (size_t i = 0; i < v.length(); i++) if ((uint8_t)v[i] < 32 || (uint8_t)v[i] > 126) printable = false;
      if (v.length() >= 8 && v.length() <= 63 && printable) wifiPass = v; else bad = true;
    }
    long z = server.arg("sleep").toInt();
    if (server.hasArg("sleep") && z >= 0 && z < (long)NS) iSleep = z;
    settingsSave();
    Serial1.updateBaudRate(BAUDS[iBaud]);
    idleCloseMs = IDLES[iIdle];
    if (!screenOff) lcd.setBrightness(BRIGHTS[iBright]);
    lastActivity = millis();
    server.sendHeader("Location", bad ? "/?err=1" : "/?saved=1");
    server.send(303);
    return;
  }
  server.sendHeader("Location", "/?saved=1");
  server.send(303);
}

static void hDownload() {
  String n = server.arg("f");
  if (!nameOk(n)) { server.send(400, "text/plain", "bad name"); return; }
  File f = SD_MMC.open(n, FILE_READ);
  if (!f) { server.send(404, "text/plain", "not found"); return; }
  server.sendHeader("Content-Disposition", "attachment; filename=" + n.substring(1));
  server.streamFile(f, "application/octet-stream");
  f.close();
}

static void hFormat() {
  if (logging || server.arg("ok") != "yes") { server.sendHeader("Location", "/"); server.send(303); return; }
  formatting = true;
  vTaskDelay(100);                                   // let the writer settle
  // f_mkfs invalidates the mounted volume; FatFs remounts it on the next access.
  bool okFmt = false;
  if (SD_MMC._card) {
    char drv[3] = {(char)('0' + ff_diskio_get_pdrv_card(SD_MMC._card)), ':', 0};
    uint8_t* work = (uint8_t*)malloc(4096);
    if (work) { okFmt = f_mkfs(drv, FM_ANY | FM_SFD, 0, work, 4096) == FR_OK; free(work); }
  }
  esp_err_t r = okFmt ? ESP_OK : ESP_FAIL;
  rescanIdx = true;
  formatting = false;
  if (r != ESP_OK) sdErrors++;
  server.send(200, "text/html", r == ESP_OK
    ? F("<meta name=viewport content='width=device-width'><body style='font-family:sans-serif'>SD card formatted. <a href='/'>Back</a>")
    : F("<meta name=viewport content='width=device-width'><body style='font-family:sans-serif'>Format FAILED. <a href='/'>Back</a>"));
}

static void hRemoveSel() {
  int n = 0;
  for (int i = 0; i < server.args(); i++)
    if (server.argName(i) == "f" && nameOk(server.arg(i)) && SD_MMC.remove(server.arg(i))) n++;
  server.sendHeader("Location", "/?deleted=" + String(n));
  server.send(303);
}

static void hRename() {                       // /mv?f=/bb_0007_Old.bbl&to=NewLabel  ->  /bb_0007_NewLabel.bbl
  String f = server.arg("f"), to = server.arg("to");
  char label[20];
  size_t o = 0;
  for (size_t i = 0; i < to.length() && o < 16; i++) {
    char c = to[i];
    if (isalnum((unsigned char)c) || c == '-' || c == '_') label[o++] = c;
    else if (c == ' ' && o) label[o++] = '_';
  }
  label[o] = 0;
  char nn[56];
  bool ok = nameOk(f);
  if (ok) {
    unsigned long num = strtoul(f.c_str() + 4, nullptr, 10);        // after "/bb_"
    if (label[0]) snprintf(nn, sizeof(nn), "/bb_%04lu_%s.bbl", num, label);
    else snprintf(nn, sizeof(nn), "/bb_%04lu.bbl", num);
    ok = (String(nn) == f) || (!SD_MMC.exists(nn) && SD_MMC.rename(f, nn));
  }
  server.sendHeader("Location", ok ? "/?renamed=1" : "/?err=1");
  server.send(303);
}

// ---- firmware update over Wi-Fi (the .bin from .pio/build/bblog/firmware.bin) ----
static bool otaBlocked = false, otaOk = false;
static String otaMsg;

static void hUpdateDone() {
  bool ok = otaOk && !otaBlocked && !Update.hasError();
  server.sendHeader("Connection", "close");
  server.send(ok ? 200 : 500, "text/plain", ok ? "OK" : (otaMsg.length() ? otaMsg : String("update failed")));
  if (ok) { delay(500); ESP.restart(); }
}

static void hUpdateUpload() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    otaBlocked = false; otaOk = false; otaMsg = "";
    if (logging || millis() - lastRxMs.load() < 2000) { otaBlocked = true; otaMsg = "the logger is receiving data"; }
    else if (!up.filename.endsWith(".bin")) { otaBlocked = true; otaMsg = "not a .bin file"; }
    else if (!Update.begin(UPDATE_SIZE_UNKNOWN)) { otaBlocked = true; otaMsg = Update.errorString(); }
  } else if (up.status == UPLOAD_FILE_WRITE && !otaBlocked) {
    if (Update.write(up.buf, up.currentSize) != up.currentSize) { otaBlocked = true; otaMsg = Update.errorString(); }
  } else if (up.status == UPLOAD_FILE_END && !otaBlocked) {
    if (Update.end(true)) otaOk = true; else { otaBlocked = true; otaMsg = Update.errorString(); }
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
  }
}

static void hRemove() {
  String n = server.arg("f");
  if (nameOk(n)) SD_MMC.remove(n);
  server.sendHeader("Location", "/");
  server.send(303);
}

static void wifiStart() {
  WiFi.persistent(false);              // keep Wi-Fi config in RAM: flash writes would stall the UART interrupt
  WiFi.mode(WIFI_AP);
  WiFi.softAP(wifiSsid.c_str(), wifiPass.c_str());
  server.on("/", hIndex);
  server.on("/dl", hDownload);
  server.on("/rm", hRemove);
  server.on("/rmsel", hRemoveSel);
  server.on("/mv", hRename);
  server.on("/update", HTTP_POST, hUpdateDone, hUpdateUpload);
  server.on("/set", hSet);
  server.on("/format", hFormat);
  server.begin();
  wifiOn = true;
}

static void wifiStop() {
  server.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  wifiOn = false;
}

// ---- Display ---------------------------------------------------------------------------
#if HAS_DISPLAY
static void chip(int x, int w, const char* label, const char* val, uint16_t col) {
  const uint16_t PANEL = spr.color565(18, 26, 40), DIM = spr.color565(120, 135, 160);
  spr.fillRoundRect(x, 122, w, 32, 6, PANEL);
  spr.setFont(&lgfx::fonts::Font0);
  spr.setTextColor(DIM, PANEL);
  spr.setTextDatum(lgfx::top_left);
  spr.drawString(label, x + 8, 126);
  spr.setFont(&lgfx::fonts::Font2);
  spr.setTextColor(col, PANEL);
  spr.drawString(val, x + 8, 136);
}

static void draw(uint32_t rateBps) {
  const uint16_t BG = spr.color565(8, 12, 20), FG = 0xFFFFu, DIM = spr.color565(120, 135, 160),
                 HDR = spr.color565(16, 24, 38), TRACK = spr.color565(26, 36, 54);
  const uint16_t GREEN = spr.color565(60, 220, 120), RED = spr.color565(255, 70, 60),
                 AMBER = spr.color565(255, 190, 40), BLUE = spr.color565(80, 170, 255);
  spr.fillSprite(BG);

  // header band
  spr.fillRect(0, 0, 320, 22, HDR);
  spr.fillRect(0, 22, 320, 1, spr.color565(34, 48, 73));
  spr.setTextDatum(lgfx::middle_left);
  spr.setFont(&lgfx::fonts::Font2);
  spr.setTextColor(FG, HDR);
  spr.drawString("BLACKBOX LOGGER", 8, 11);
  spr.setTextDatum(lgfx::middle_right);
  spr.setTextColor(DIM, HDR);
  char b[64];
  snprintf(b, sizeof(b), "%lu baud", (unsigned long)BAUDS[iBaud]);
  spr.drawString(b, 312, 11);

  // status
  const char* st; uint16_t col;
  if (!sdOk) { st = "NO SD CARD"; col = RED; }
  else if (logging) { st = "LOGGING"; col = GREEN; }
  else if (wifiOn) { st = "WI-FI DOWNLOAD"; col = BLUE; }
  else if (headerCheck && millis() - lastRxMs.load() < 1000 && rateBps > 0) { st = "NO BB HEADER"; col = AMBER; }
  else { st = "WAITING FOR FC"; col = AMBER; }
  bool pulse = logging && ((millis() / 400) & 1);
  spr.fillCircle(16, 44, 7, col);
  if (pulse) spr.drawCircle(16, 44, 10, col);
  spr.setTextDatum(lgfx::middle_left);
  spr.setFont(&lgfx::fonts::Font4);
  spr.setTextColor(col, BG);
  spr.drawString(st, 34, 44);

  // detail lines
  spr.setTextDatum(lgfx::top_left);
  spr.setFont(&lgfx::fonts::Font2);
  spr.setTextColor(FG, BG);
  if (logging) {
    spr.drawString(fileName + 1, 8, 62);
    spr.setTextDatum(lgfx::top_right);
    snprintf(b, sizeof(b), "%.1f MB  |  %lu kB/s", fileBytes.load() / 1048576.0, (unsigned long)(rateBps / 1000));
    spr.drawString(b, 312, 62);
    if (fwInfo[0] || craftName[0]) {
      spr.setFont(&lgfx::fonts::Font0);
      spr.setTextDatum(lgfx::top_left);
      spr.setTextColor(DIM, BG);
      snprintf(b, sizeof(b), "%s%s%s", fwInfo, (fwInfo[0] && craftName[0]) ? "   craft: " : (craftName[0] ? "craft: " : ""), craftName);
      spr.drawString(b, 8, 82);
      spr.setFont(&lgfx::fonts::Font2);
      spr.setTextColor(FG, BG);
    }
  } else if (wifiOn) {
    snprintf(b, sizeof(b), "Join %s  >  192.168.4.1", wifiSsid.c_str());
    spr.drawString(b, 8, 68);
  } else {
    spr.setTextColor(DIM, BG);
    spr.drawString("Logs start when the FC arms", 8, 68);
  }

  // buffer bar
  uint32_t fillPct = (uint32_t)(((uint64_t)ringFill() * 100) / RING_BYTES);
  uint32_t mx = maxFillPct.load();
  spr.setTextDatum(lgfx::middle_left);
  spr.setTextColor(DIM, BG);
  spr.drawString("BUFFER", 8, 100);
  spr.fillRoundRect(70, 94, 242, 12, 6, TRACK);
  int fw = (242 * (int)fillPct) / 100;
  if (fw > 0) spr.fillRoundRect(70, 94, fw < 12 ? 12 : fw, 12, 6, fillPct > 60 ? AMBER : GREEN);
  int mxX = 70 + (240 * (int)(mx > 100 ? 100 : mx)) / 100;
  spr.fillRect(mxX, 91, 2, 18, FG);

  // stat chips
  uint32_t dr = dropped.load();
  snprintf(b, sizeof(b), "%lu%%", (unsigned long)mx);
  chip(8, 71, "PEAK FILL", b, mx > 60 ? AMBER : FG);
  snprintf(b, sizeof(b), "%lu B", (unsigned long)dr);
  chip(85, 71, "DROPPED", b, dr ? RED : GREEN);
  snprintf(b, sizeof(b), "%lu", (unsigned long)uartErrs.load());
  chip(162, 71, "UART ERR", b, uartErrs.load() ? RED : GREEN);
  snprintf(b, sizeof(b), "%lu", (unsigned long)sdErrors.load());
  chip(239, 71, "SD ERR", b, sdErrors.load() ? RED : FG);

  // footer
  spr.setFont(&lgfx::fonts::Font0);
  spr.setTextDatum(lgfx::top_left);
  spr.setTextColor(DIM, BG);
  if (sdOk) snprintf(b, sizeof(b), "SD %llu MB   BOOT 1 s: Wi-Fi", (unsigned long long)cardMB);
  else snprintf(b, sizeof(b), "Insert / reseat the SD card");
  spr.drawString(b, 8, 160);
  spr.pushSprite(0, 0);
}

#endif  // HAS_DISPLAY

// ---- setup / loop -------------------------------------------------------------------------
// ---- RGB LED status (like OpenLog) ---------------------------------------------------
//  red blinking  = no SD card
//  blue          = Wi-Fi download      dim blue tick = waiting for the FC
//  green         = logging, flickers with received data
//  red/green alternating = logging but bytes were dropped
//  purple/green alternating = logging with UART errors
//  amber fast blink = data arriving but no blackbox header (check the baud rate)
static void ledSet(uint8_t r, uint8_t g, uint8_t b) {
  static uint32_t last = 0xFFFFFFFF;
  uint32_t v = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
  if (v == last) return;
  last = v;
  neopixelWrite(PIN_LED, g, r, b);      // this board's LED shows the first value as green and the second as red
}

static void ledUpdate(uint32_t now) {
  static uint32_t lastTot = 0;
  uint32_t tot = rxTotal.load();
  bool activity = tot != lastTot;
  lastTot = tot;
  const uint8_t L = LED_LEVEL;
  if (now < ledOverrideUntil) { ledSet(L, L, L); return; }
  bool blink = (now / 500) & 1;
  static bool flick = false;
  if (!sdOk) { if (blink) ledSet(L, 0, 0); else ledSet(0, 0, 0); return; }
  if (logging) {
    if (dropped.load() > 0 && blink) { ledSet(L, 0, 0); return; }
    if (uartErrs.load() > 0 && blink) { ledSet(L, 0, L); return; }   // purple: UART errors (bad link or baud)
    if (activity) flick = !flick;
    if (flick) ledSet(0, L, 0); else ledSet(0, L / 6, 0);
    return;
  }
  if (headerCheck.load() && activity) { if ((now / 150) & 1) ledSet(L, L / 2, 0); else ledSet(0, 0, 0); return; }  // amber fast blink: data but no blackbox header (wrong baud?)
  if (wifiOn) { ledSet(0, 0, L); return; }
  if ((now % 2000) < 100) ledSet(0, 0, L / 4); else ledSet(0, 0, 0);   // waiting: short tick every 2 s
}

void setup() {
  pinMode(PIN_BOOT, INPUT_PULLUP);

  settingsLoad();
#ifdef BBDEBUG
  Serial.begin(115200);
#endif
#ifdef SELFTEST
  headerCheck = false;                      // the generator sends a bare pattern
  flushMs = 500;                            // exercise the fast flush path
#endif
  lastActivity = millis();
#if HAS_DISPLAY
  lcd.init();
  lcd.setRotation(1);                       // 320 x 172 landscape
  lcd.setBrightness(BRIGHTS[iBright]);
  spr.setColorDepth(16);
  spr.setPsram(true);
  spr.createSprite(320, 172);
  spr.fillSprite(0u);
  spr.pushSprite(0, 0);
#endif

  ring = (uint8_t*)heap_caps_malloc(RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!ring) ring = (uint8_t*)malloc(256 * 1024);   // PSRAM missing: tiny fallback
  if (!ring) { for (;;) delay(1000); }

  Serial1.setRxBufferSize(32768);
  Serial1.begin(BAUDS[iBaud], SERIAL_8N1, PIN_FC_RX, PIN_FC_TX);
  gpio_set_pull_mode((gpio_num_t)PIN_FC_RX, GPIO_PULLUP_ONLY);   // idle-high when FC is off
  Serial1.setRxFIFOFull(UART_FIFO_FULL);   // more headroom for interrupt latency (Wi-Fi, flash access)
  Serial1.onReceiveError([](hardwareSerial_error_t e) {
    uartErrs++;
    DBG("uart error %d at %lu ms (1=break 2=buffer full 3=FIFO overflow 4=frame 5=parity)\n", (int)e, (unsigned long)millis());
    if (e == UART_FIFO_OVF_ERROR || e == UART_BUFFER_FULL_ERROR) uartOvf++;
  });

  sdOk = sdMount();
  xTaskCreatePinnedToCore(readerTask, "uartrx", 4096, nullptr, 5, nullptr, 1);
#ifdef SELFTEST
  Serial.begin(115200);
  xTaskCreatePinnedToCore(selftestTask, "selftest", 6144, nullptr, 4, nullptr, 1);
#endif
  xTaskCreatePinnedToCore(writerTask, "sdwr", 6144, nullptr, 3, nullptr, 0);
}

void loop() {
  static uint32_t lastDraw = 0, lastRx = 0, lastRateMs = 0, rate = 0, pressAt = 0;
  static bool pressed = false, holdDone = false;
  uint32_t now = millis();

  // BOOT button: hold ~1 s and release = Wi-Fi on/off (settings and logs are on the Wi-Fi page).
  // With a screen fitted, the first press while the backlight is off only wakes it.
  bool down = digitalRead(PIN_BOOT) == LOW;
  if (down && !pressed) {
    pressed = true; holdDone = false; pressAt = now;
    if (screenOff) {
      screenOff = false;
      lcd.setBrightness(BRIGHTS[iBright]);
      holdDone = true;
    }
  }
  if (down) lastActivity = now;
  uint32_t held = pressed ? now - pressAt : 0;
  if (down && !holdDone && held >= 10000 && !logging) {  // forgot the Wi-Fi password: back to the defaults
    holdDone = true;
    wifiSsid = WIFI_SSID; wifiPass = WIFI_PASS;
    settingsSave();
    if (wifiOn) wifiStop();
    ledOverrideUntil = now + 1500;
  }
  if (!down && pressed) {                               // button released
    pressed = false;
    if (!holdDone && held >= 800 && held < 8000) {
      if (wifiOn) wifiStop();
      else if (!logging && sdOk) wifiStart();
    }
  }

  if (logging && wifiOn) wifiStop();
  if (wifiOn) server.handleClient();

  if (now - lastRateMs >= 1000) {
    uint32_t tot = rxTotal.load();
    rate = (tot - lastRx) * 1000UL / (now - lastRateMs);
    lastRx = tot;
    lastRateMs = now;
  }
  static uint32_t lastLed = 0;
  if (now - lastLed >= 40) { lastLed = now; ledUpdate(now); }
  if (HAS_DISPLAY && !screenOff && SLEEPS[iSleep] && now - lastActivity > SLEEPS[iSleep]) {
    screenOff = true;
    lcd.setBrightness(0);
  }
#if HAS_DISPLAY
  if (!screenOff && now - lastDraw >= 150) {
    lastDraw = now;
    draw(rate);
  }
#endif
  delay(2);
}
