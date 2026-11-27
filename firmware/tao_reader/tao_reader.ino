/*
 * tao_reader — low-power Tao Te Ching reader for Waveshare ESP32-S3-ePaper-1.54
 *
 * Shows one poem (Le Guin translation) at a time, paginated on the 200x200
 * panel, including UKLG notes when present. Advances on BOOT or after a timer;
 * deep-sleeps between pages.
 *
 * Board: ESP32S3 Dev Module
 *   USB CDC On Boot: Enabled
 *   PSRAM: Enabled (OPI)
 *   Flash Size: 8MB (V2) or 4MB (V1)
 * Libraries: GxEPD2, Adafruit GFX
 */

#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <esp_sleep.h>
#include <esp_bt.h>

#include <GxEPD2_BW.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>

#include "poems.h"

// --- tunables ---
static constexpr uint32_t PAGE_INTERVAL_MIN = 3;  // deep-sleep minutes between auto-advances

// --- pins (Waveshare ESP32-S3-ePaper-1.54) ---
static constexpr int EPD_PWR = 6;   // active LOW
static constexpr int EPD_BUSY = 8;
static constexpr int EPD_RST = 9;
static constexpr int EPD_DC = 10;
static constexpr int EPD_CS = 11;
static constexpr int EPD_SCK = 12;
static constexpr int EPD_MOSI = 13;
static constexpr int BOOT_BTN = 0;  // active LOW
static constexpr int BATT_LATCH = 17;

static constexpr int MARGIN = 6;
static constexpr int LINE_GAP = 2;
static constexpr int TITLE_GAP = 6;
static constexpr int NOTE_GAP = 8;

GxEPD2_BW<GxEPD2_154_D67, GxEPD2_154_D67::HEIGHT> display(
    GxEPD2_154_D67(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));

// Survives deep sleep.
RTC_DATA_ATTR uint32_t rtcSeed = 0;
RTC_DATA_ATTR int16_t rtcPoemIndex = -1;
RTC_DATA_ATTR int16_t rtcPageIndex = 0;
RTC_DATA_ATTR uint8_t rtcBooted = 0;

struct LineRef {
  const char *start;  // pointer into scratch buffer
  uint16_t len;
  bool isTitle;
  bool isNoteHeader;
  bool isNote;
};

static char gTitle[48];
static char gBody[4096];
static char gNote[3072];
static char gScratch[8192];  // wrapped lines, null-separated
static LineRef gLines[256];
static uint16_t gLineCount = 0;
static uint16_t gPageStarts[64];
static uint16_t gPageCount = 0;

static void holdBatteryLatch() {
  pinMode(BATT_LATCH, OUTPUT);
  digitalWrite(BATT_LATCH, HIGH);
}

static void epdPower(bool on) {
  pinMode(EPD_PWR, OUTPUT);
  digitalWrite(EPD_PWR, on ? LOW : HIGH);
}

static void waitBootReleased() {
  pinMode(BOOT_BTN, INPUT_PULLUP);
  const uint32_t start = millis();
  while (digitalRead(BOOT_BTN) == LOW) {
    delay(20);
    if (millis() - start > 8000) break;
  }
  delay(50);
}

static void loadPoem(uint8_t index) {
  Poem p;
  memcpy_P(&p, &POEMS[index], sizeof(Poem));
  strncpy_P(gTitle, p.title, sizeof(gTitle) - 1);
  gTitle[sizeof(gTitle) - 1] = '\0';
  strncpy_P(gBody, p.body, sizeof(gBody) - 1);
  gBody[sizeof(gBody) - 1] = '\0';
  strncpy_P(gNote, p.note, sizeof(gNote) - 1);
  gNote[sizeof(gNote) - 1] = '\0';
}

static int16_t pickRandomPoem(int16_t avoid) {
  if (POEM_COUNT <= 1) return 0;
  int16_t next = avoid;
  uint8_t guard = 0;
  while (next == avoid && guard++ < 20) {
    next = (int16_t)(esp_random() % POEM_COUNT);
  }
  if (next == avoid) next = (avoid + 1) % POEM_COUNT;
  return next;
}

static uint16_t textWidth(const char *s, uint16_t len) {
  char tmp[128];
  if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
  memcpy(tmp, s, len);
  tmp[len] = '\0';
  int16_t x1, y1;
  uint16_t w, h;
  display.getTextBounds(tmp, 0, 0, &x1, &y1, &w, &h);
  return w;
}

static void appendLine(const char *src, uint16_t len, bool isTitle, bool isNoteHeader, bool isNote) {
  if (gLineCount >= (sizeof(gLines) / sizeof(gLines[0]))) return;
  size_t used = 0;
  for (uint16_t i = 0; i < gLineCount; i++) used += gLines[i].len + 1;
  if (used + len + 1 >= sizeof(gScratch)) return;
  char *dest = gScratch + used;
  memcpy(dest, src, len);
  dest[len] = '\0';
  gLines[gLineCount++] = {dest, len, isTitle, isNoteHeader, isNote};
}

static void wrapParagraph(const char *text, bool isNote) {
  const int16_t maxW = display.width() - 2 * MARGIN;
  const char *p = text;
  while (*p) {
    // Take one source line (verse), then wrap within it.
    const char *eol = strchr(p, '\n');
    size_t rawLen = eol ? (size_t)(eol - p) : strlen(p);
    if (rawLen == 0) {
      appendLine("", 0, false, false, isNote);
      p = eol ? eol + 1 : p + 1;
      continue;
    }

    const char *line = p;
    uint16_t remaining = (uint16_t)rawLen;
    while (remaining > 0) {
      if (textWidth(line, remaining) <= maxW) {
        appendLine(line, remaining, false, false, isNote);
        break;
      }
      // Find last space that fits.
      uint16_t fit = remaining;
      while (fit > 1 && textWidth(line, fit) > maxW) fit--;
      uint16_t breakAt = fit;
      for (uint16_t i = fit; i > 0; i--) {
        if (line[i - 1] == ' ') {
          breakAt = i - 1;
          break;
        }
      }
      if (breakAt == 0) breakAt = fit;  // hard break
      while (breakAt > 0 && line[breakAt - 1] == ' ') breakAt--;
      appendLine(line, breakAt, false, false, isNote);
      line += breakAt;
      remaining -= breakAt;
      while (remaining > 0 && *line == ' ') {
        line++;
        remaining--;
      }
    }

    p = eol ? eol + 1 : p + rawLen;
  }
}

static int16_t lineHeightFor(const LineRef &lr) {
  if (lr.len == 0) return 6;
  if (lr.isTitle) return 14 + LINE_GAP;
  if (lr.isNoteHeader) return 12 + LINE_GAP;
  if (lr.isNote) return 12 + LINE_GAP;
  return 14 + LINE_GAP;
}

static void buildPages() {
  gLineCount = 0;
  gPageCount = 0;
  memset(gScratch, 0, sizeof(gScratch));

  display.setFont(&FreeSansBold9pt7b);
  // Title as "N. TITLE"
  char heading[64];
  Poem meta;
  memcpy_P(&meta, &POEMS[rtcPoemIndex], sizeof(Poem));
  snprintf(heading, sizeof(heading), "%u. %s", meta.number, gTitle);
  {
    const int16_t maxW = display.width() - 2 * MARGIN;
    const char *line = heading;
    uint16_t remaining = strlen(heading);
    while (remaining > 0) {
      if (textWidth(line, remaining) <= maxW) {
        appendLine(line, remaining, true, false, false);
        break;
      }
      uint16_t fit = remaining;
      while (fit > 1 && textWidth(line, fit) > maxW) fit--;
      uint16_t breakAt = fit;
      for (uint16_t i = fit; i > 0; i--) {
        if (line[i - 1] == ' ') {
          breakAt = i - 1;
          break;
        }
      }
      if (breakAt == 0) breakAt = fit;
      appendLine(line, breakAt, true, false, false);
      line += breakAt;
      remaining -= breakAt;
      while (remaining > 0 && *line == ' ') {
        line++;
        remaining--;
      }
    }
  }

  display.setFont(&FreeSans9pt7b);
  wrapParagraph(gBody, false);

  if (gNote[0] != '\0') {
    appendLine("", 0, false, false, false);
    appendLine("Note", 4, false, true, false);
    wrapParagraph(gNote, true);
  }

  // Paginate by vertical budget.
  const int16_t pageH = display.height() - 2 * MARGIN;
  int16_t y = 0;
  gPageStarts[0] = 0;
  gPageCount = 1;
  for (uint16_t i = 0; i < gLineCount; i++) {
    int16_t h = lineHeightFor(gLines[i]);
    if (i == 0) {
      // leave a little after title block later via TITLE_GAP when drawing
      h += TITLE_GAP;
    }
    if (y > 0 && y + h > pageH) {
      if (gPageCount < (sizeof(gPageStarts) / sizeof(gPageStarts[0]))) {
        gPageStarts[gPageCount++] = i;
      }
      y = 0;
    }
    y += h;
  }
}

static void drawPage(uint16_t page) {
  if (page >= gPageCount) page = gPageCount - 1;
  const uint16_t start = gPageStarts[page];
  const uint16_t end = (page + 1 < gPageCount) ? gPageStarts[page + 1] : gLineCount;

  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    int16_t y = MARGIN;

    for (uint16_t i = start; i < end; i++) {
      const LineRef &lr = gLines[i];
      if (lr.isTitle) {
        display.setFont(&FreeSansBold9pt7b);
        display.setTextColor(GxEPD_BLACK);
        // Baseline: font ascent ~12 for 9pt
        y += 12;
        display.setCursor(MARGIN, y);
        display.print(lr.start);
        y += LINE_GAP + TITLE_GAP;
        continue;
      }
      if (lr.len == 0) {
        y += 6;
        continue;
      }
      if (lr.isNoteHeader) {
        display.setFont(&FreeSansBold9pt7b);
        y += 12;
        display.setCursor(MARGIN, y);
        display.print(lr.start);
        y += LINE_GAP + 2;
        // underline
        display.drawFastHLine(MARGIN, y, display.width() - 2 * MARGIN, GxEPD_BLACK);
        y += 4;
        continue;
      }
      display.setFont(&FreeSans9pt7b);
      y += 12;
      display.setCursor(MARGIN, y);
      display.print(lr.start);
      y += LINE_GAP;
    }

    // Page indicator bottom-right if multipage.
    if (gPageCount > 1) {
      display.setFont(&FreeSans9pt7b);
      char ind[16];
      snprintf(ind, sizeof(ind), "%u/%u", page + 1, gPageCount);
      int16_t x1, y1;
      uint16_t w, h;
      display.getTextBounds(ind, 0, 0, &x1, &y1, &w, &h);
      display.setCursor(display.width() - MARGIN - w, display.height() - 4);
      display.print(ind);
    }
  } while (display.nextPage());
}

static void goToSleep() {
  epdPower(false);
  waitBootReleased();

  esp_sleep_enable_ext0_wakeup((gpio_num_t)BOOT_BTN, 0);
  esp_sleep_enable_timer_wakeup((uint64_t)PAGE_INTERVAL_MIN * 60ULL * 1000000ULL);
  esp_deep_sleep_start();
}

void setup() {
  holdBatteryLatch();
  WiFi.mode(WIFI_OFF);
  btStop();

  pinMode(BOOT_BTN, INPUT_PULLUP);

  // Seed RNG once across sleeps.
  if (rtcSeed == 0) {
    rtcSeed = esp_random() ^ (uint32_t)esp_timer_get_time();
  }
  randomSeed(rtcSeed ^ millis());

  const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  const bool coldBoot = (cause == ESP_SLEEP_WAKEUP_UNDEFINED) || !rtcBooted;

  if (coldBoot) {
    rtcBooted = 1;
    rtcPoemIndex = (int16_t)(esp_random() % POEM_COUNT);
    rtcPageIndex = 0;
  } else {
    // Advance: next page, or new random poem after the last page.
    // We need page count of current poem — rebuild below then adjust.
  }

  epdPower(true);
  delay(20);
  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200, true, 50, false);
  display.setRotation(0);
  display.setTextWrap(false);

  loadPoem((uint8_t)rtcPoemIndex);
  buildPages();

  if (!coldBoot) {
    rtcPageIndex++;
    if (rtcPageIndex >= (int16_t)gPageCount) {
      rtcPoemIndex = pickRandomPoem(rtcPoemIndex);
      rtcPageIndex = 0;
      loadPoem((uint8_t)rtcPoemIndex);
      buildPages();
    }
  }

  if (rtcPageIndex < 0) rtcPageIndex = 0;
  if (rtcPageIndex >= (int16_t)gPageCount) rtcPageIndex = gPageCount - 1;

  drawPage((uint16_t)rtcPageIndex);
  display.hibernate();

  goToSleep();
}

void loop() {
  // never reached
}
