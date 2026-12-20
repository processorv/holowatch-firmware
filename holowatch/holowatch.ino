// HoloWatch firmware - Waveshare ESP32-S3-Touch-AMOLED-1.75
//
// Two screens - swipe left / right:
//   1. Home: clock, date, battery %, Bluetooth / Wi-Fi, media controls (iPhone pairs as "HoloWatch")
//   2. Galaxy: a rotating, tilted spiral galaxy drawn 4 times for the 4-sided pyramid.
//      Tap it to switch between pyramid point-down and point-up layouts.
//
// Wi-Fi + updates run in the background on the other CPU core, so the screen never freezes.
// Wi-Fi setup: join hotspot "HoloWatch-Setup" (password shown on the home screen).
// PWR button: short press = screen on/off, hold 4s = power off.

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <time.h>
#include <math.h>

#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLEServer.h>
#include <BLE2902.h>
#include <BLEHIDDevice.h>
#include <HIDTypes.h>

#include <U8g2lib.h>          // fonts; must come before Arduino_GFX so it turns on font support
#include "Arduino_GFX_Library.h"
#include "pin_config.h"      // must come before XPowersLib (defines the PMU chip)
#include "XPowersLib.h"
#include "SensorQMI8658.hpp"
#include "TouchDrvCSTXXX.hpp"
#include "version.h"

// ---------- Update source ----------
#define REPO "processorv/holowatch-firmware"
const char *VERSION_URL  = "https://github.com/" REPO "/releases/latest/download/version.txt";
const char *FIRMWARE_URL = "https://github.com/" REPO "/releases/latest/download/firmware.bin";
const uint32_t CHECK_EVERY_MS = 60UL * 1000UL;
const char *TIMEZONE = "CST6CDT,M3.2.0,M11.1.0";   // US Central

// ---------- Display ----------
static const int SW = 466, SH = 466, CX = 233, CY = 233;
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *panel = new Arduino_CO5300(
  bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);
Arduino_Canvas *cv = nullptr;   // home screen is drawn here, then sent in one go

// ---------- Peripherals ----------
XPowersPMU PMU;
bool pmuReady = false;
bool displayOn = true;
SensorQMI8658 qmi;
bool imuReady = false;
TouchDrvCST92xx touch;
bool touchReady = false;

// ---------- Shared with the network task ----------
WiFiManager wm;
char apPass[12];
volatile bool wifiReady = false;
volatile bool updating = false;
volatile bool loopPaused = false;

// ---------- BLE HID (media keys) ----------
BLEHIDDevice *hid = nullptr;
BLECharacteristic *inputMedia = nullptr;
volatile bool bleConnected = false;

static const uint8_t REPORT_ID_MEDIA = 1;
static const uint8_t reportMap[] = {
  0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, REPORT_ID_MEDIA,
  0x15, 0x00, 0x25, 0x01,
  0x09, 0xCD, 0x09, 0xB5, 0x09, 0xB6, 0x09, 0xEA, 0x09, 0xE9, 0x09, 0xE2,
  0x75, 0x01, 0x95, 0x06, 0x81, 0x02,
  0x75, 0x01, 0x95, 0x02, 0x81, 0x03,
  0xC0
};
enum MediaKey : uint8_t {
  MEDIA_PLAY_PAUSE = 0x01, MEDIA_NEXT = 0x02, MEDIA_PREV = 0x04,
  MEDIA_VOL_DOWN = 0x08, MEDIA_VOL_UP = 0x10
};

class BleCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *) override { bleConnected = true; }
  void onDisconnect(BLEServer *) override { bleConnected = false; BLEDevice::startAdvertising(); }
};

// ---------- Colors ----------
uint16_t C_BG, C_WHITE, C_BLUE, C_ICE, C_MUTED, C_CARD, C_RING, C_GREEN, C_AMBER, C_RED, C_OFF;

// ---------- UI state ----------
int page = 0;                 // 0 home, 1 galaxy
bool homeDirty = true;
int pressedBtn = -1;
char actionText[48] = "";
uint32_t actionUntil = 0;
int lastMinuteDrawn = -2;
int battPct = -1; bool battChg = false; bool battHas = false;
uint32_t lastBattRead = 0;
bool lastBle = false, lastWifi = false;

struct Btn { int16_t x, y, r; uint8_t key; const char *name; };
Btn btns[5] = {
  { 128, 292, 42, MEDIA_PREV,       "Previous" },
  { 233, 292, 54, MEDIA_PLAY_PAUSE, "Play / Pause" },
  { 338, 292, 42, MEDIA_NEXT,       "Next" },
  { 172, 392, 32, MEDIA_VOL_DOWN,   "Volume down" },
  { 294, 392, 32, MEDIA_VOL_UP,     "Volume up" },
};

// ================= Text helpers =================
void textC(Arduino_GFX *g, const char *s, int cx, int baseline, const uint8_t *font, uint16_t col) {
  g->setFont(font);
  int16_t x1, y1; uint16_t w, h;
  g->getTextBounds(s, 0, baseline, &x1, &y1, &w, &h);
  g->setTextColor(col);
  g->setCursor(cx - (int)w / 2 - x1, baseline);
  g->print(s);
}

// ================= Battery =================
void readBattery() {
  if (!pmuReady) return;
  battHas = PMU.isBatteryConnect();
  battPct = battHas ? PMU.getBatteryPercent() : -1;
  if (battPct > 100) battPct = 100;
  battChg = battHas && PMU.isCharging();
}

void drawBatteryIcon(Arduino_GFX *g, int x, int y, int pct, bool chg) {   // 30x14 at (x,y)
  g->drawRoundRect(x, y, 28, 14, 3, C_WHITE);
  g->fillRect(x + 28, y + 4, 3, 6, C_WHITE);
  if (pct >= 0) {
    uint16_t col = chg ? C_GREEN : pct <= 15 ? C_RED : pct <= 30 ? C_AMBER : C_WHITE;
    int w = (24 * pct + 50) / 100;
    if (w > 0) g->fillRoundRect(x + 2, y + 2, w, 10, 2, col);
  }
}

// ================= Home screen =================
void drawPlayIcon(Arduino_GFX *g, int cx, int cy, int s, uint16_t col) {
  g->fillTriangle(cx - s / 2, cy - s, cx - s / 2, cy + s, cx + s, cy, col);
}

void drawButton(int i) {
  Btn &b = btns[i];
  bool pr = (i == pressedBtn);
  bool main = (i == 1);
  uint16_t fill = pr ? C_ICE : main ? C_BLUE : C_CARD;
  uint16_t ink = pr ? C_BG : C_WHITE;
  cv->fillCircle(b.x, b.y, b.r, fill);
  if (!main && !pr) cv->drawCircle(b.x, b.y, b.r, C_RING);
  int cx = b.x, cy = b.y;
  switch (b.key) {
    case MEDIA_PLAY_PAUSE:   // play + pause glyph
      drawPlayIcon(cv, cx - 12, cy, 14, ink);
      cv->fillRect(cx + 10, cy - 14, 6, 28, ink);
      cv->fillRect(cx + 20, cy - 14, 6, 28, ink);
      break;
    case MEDIA_NEXT:
      cv->fillTriangle(cx - 14, cy - 12, cx - 14, cy + 12, cx + 2, cy, ink);
      cv->fillTriangle(cx - 2, cy - 12, cx - 2, cy + 12, cx + 14, cy, ink);
      cv->fillRect(cx + 14, cy - 12, 4, 24, ink);
      break;
    case MEDIA_PREV:
      cv->fillTriangle(cx + 14, cy - 12, cx + 14, cy + 12, cx - 2, cy, ink);
      cv->fillTriangle(cx + 2, cy - 12, cx + 2, cy + 12, cx - 14, cy, ink);
      cv->fillRect(cx - 18, cy - 12, 4, 24, ink);
      break;
    case MEDIA_VOL_DOWN:
      cv->fillRoundRect(cx - 12, cy - 2, 24, 5, 2, ink);
      break;
    case MEDIA_VOL_UP:
      cv->fillRoundRect(cx - 12, cy - 2, 24, 5, 2, ink);
      cv->fillRoundRect(cx - 2, cy - 12, 5, 24, 2, ink);
      break;
  }
}

void drawSpeaker(int cx, int cy, uint16_t col) {
  cv->fillRect(cx - 12, cy - 6, 8, 12, col);
  cv->fillTriangle(cx - 6, cy - 6, cx - 6, cy + 6, cx + 4, cy - 14, col);
  cv->fillTriangle(cx - 6, cy + 6, cx + 4, cy + 14, cx + 4, cy - 14, col);
  cv->fillRoundRect(cx + 9, cy - 6, 3, 12, 1, col);
  cv->fillRoundRect(cx + 15, cy - 10, 3, 20, 1, col);
}

void renderHome() {
  cv->fillScreen(C_BG);

  // thin ring around the edge
  cv->drawCircle(CX, CY, 230, C_CARD);
  cv->drawCircle(CX, CY, 229, C_CARD);

  // ---- top status: BT  battery%  Wi-Fi ----
  char buf[48];
  if (battPct >= 0) snprintf(buf, sizeof(buf), "%d%%", battPct);
  else snprintf(buf, sizeof(buf), "USB");
  cv->setFont(u8g2_font_helvB14_tf);
  int16_t x1, y1; uint16_t tw, th;
  cv->getTextBounds(buf, 0, 0, &x1, &y1, &tw, &th);
  int total = 31 + 8 + tw;
  int sx = CX - total / 2;
  drawBatteryIcon(cv, sx, 40, battHas ? battPct : -1, battChg);
  cv->setTextColor(battChg ? C_GREEN : C_WHITE);
  cv->setCursor(sx + 39 - x1, 53);
  cv->print(buf);

  // Bluetooth + Wi-Fi dots with labels
  cv->fillCircle(CX - 96, 82, 5, bleConnected ? C_BLUE : C_OFF);
  textC(cv, "BT", CX - 72, 87, u8g2_font_helvR10_tf, bleConnected ? C_ICE : C_MUTED);
  cv->fillCircle(CX + 56, 82, 5, wifiReady ? C_GREEN : C_OFF);
  textC(cv, "Wi-Fi", CX + 86, 87, u8g2_font_helvR10_tf, wifiReady ? C_ICE : C_MUTED);

  // ---- clock ----
  struct tm t;
  if (getLocalTime(&t, 0)) {
    int h = t.tm_hour % 12; if (h == 0) h = 12;
    snprintf(buf, sizeof(buf), "%d:%02d", h, t.tm_min);
    textC(cv, buf, CX - 10, 170, u8g2_font_logisoso62_tn, C_WHITE);
    cv->setFont(u8g2_font_logisoso62_tn);
    cv->getTextBounds(buf, 0, 170, &x1, &y1, &tw, &th);
    cv->setFont(u8g2_font_helvB14_tf);
    cv->setTextColor(C_BLUE);
    cv->setCursor(CX - 10 + tw / 2 + 6, 170);
    cv->print(t.tm_hour < 12 ? "AM" : "PM");
    strftime(buf, sizeof(buf), "%A, %B %d", &t);
    textC(cv, buf, CX, 204, u8g2_font_helvR12_tf, C_MUTED);
    lastMinuteDrawn = t.tm_min;
  } else {
    textC(cv, "--:--", CX, 170, u8g2_font_logisoso62_tn, C_OFF);
    textC(cv, wifiReady ? "Syncing time..." : "Connect Wi-Fi for the time", CX, 204, u8g2_font_helvR12_tf, C_MUTED);
    lastMinuteDrawn = -1;
  }

  // ---- status line ----
  const char *status;
  char sbuf[64];
  if (actionText[0] && millis() < actionUntil) status = actionText;
  else if (!bleConnected) status = "Pair on iPhone: Bluetooth > HoloWatch";
  else if (!wifiReady) { snprintf(sbuf, sizeof(sbuf), "Wi-Fi: join HoloWatch-Setup  pw %s", apPass); status = sbuf; }
  else status = "";
  textC(cv, status, CX, 232, u8g2_font_helvR10_tf, C_ICE);

  // ---- controls ----
  for (int i = 0; i < 5; i++) drawButton(i);
  drawSpeaker(CX - 4, 392, C_MUTED);

  // ---- page dots ----
  cv->fillRoundRect(CX - 16, 446, 18, 7, 3, C_ICE);
  cv->fillCircle(CX + 12, 449, 3, C_OFF);

  cv->flush();
  homeDirty = false;
}

// ================= Galaxy (4-way hologram) =================
// A detailed face-on spiral galaxy is painted once at startup into a texture.
// Each frame it is rotated, tilted (squashed) and copied to the 4 sides of the screen.
const int TEX = 192;                 // texture size
uint8_t *tex = nullptr;              // RGB888, TEX*TEX*3 (PSRAM)
const int TW = 188, TH = 92;         // tile size on screen (wide x short)
uint16_t *tileA = nullptr;           // rendered tile (big-endian RGB565, PSRAM)
uint16_t *tileOut = nullptr;         // rotated copy sent to the screen (internal DMA RAM)
bool pointUp = false;
uint32_t lastGalaxyFrame = 0;

static uint32_t rngState = 0x12345678;
static inline float frand() { rngState = rngState * 1664525u + 1013904223u; return (rngState >> 8) * (1.0f / 16777216.0f); }
static inline float grand() { float u = fmaxf(frand(), 1e-6f), v = frand(); return sqrtf(-2.0f * logf(u)) * cosf(6.2831853f * v); }
static inline float smooth(float a, float b, float x) { float t = fminf(1, fmaxf(0, (x - a) / (b - a))); return t * t * (3 - 2 * t); }

void splat(float *acc, float x, float y, float r, float g, float b) {   // bilinear add
  int ix = (int)floorf(x), iy = (int)floorf(y);
  float fx = x - ix, fy = y - iy;
  float w[4] = { (1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy };
  int px[4] = { ix, ix + 1, ix, ix + 1 }, py[4] = { iy, iy, iy + 1, iy + 1 };
  for (int k = 0; k < 4; k++) {
    if (px[k] < 0 || py[k] < 0 || px[k] >= TEX || py[k] >= TEX) continue;
    float *p = acc + (py[k] * TEX + px[k]) * 3;
    p[0] += r * w[k]; p[1] += g * w[k]; p[2] += b * w[k];
  }
}

void blob(float *acc, float x, float y, float sig, float r, float g, float b) {
  int rad = (int)ceilf(sig * 3);
  for (int dy = -rad; dy <= rad; dy++)
    for (int dx = -rad; dx <= rad; dx++) {
      int px = (int)x + dx, py = (int)y + dy;
      if (px < 0 || py < 0 || px >= TEX || py >= TEX) continue;
      float d2 = (px - x) * (px - x) + (py - y) * (py - y);
      float k = expf(-d2 / (2 * sig * sig));
      float *p = acc + (py * TEX + px) * 3;
      p[0] += r * k; p[1] += g * k; p[2] += b * k;
    }
}

void buildGalaxyTexture() {
  const float C = TEX / 2.0f, R = 88.0f;
  const float WIND = 3.3f;          // how tightly the arms wind
  float *acc = (float *)ps_malloc(TEX * TEX * 3 * sizeof(float));
  tex = (uint8_t *)ps_malloc(TEX * TEX * 3);
  if (!acc || !tex) { if (acc) free(acc); return; }

  // smooth light: bulge, disc, arms
  for (int y = 0; y < TEX; y++)
    for (int x = 0; x < TEX; x++) {
      float dx = x - C, dy = y - C;
      float r = sqrtf(dx * dx + dy * dy) / R;
      float th = atan2f(dy, dx);
      float phi = th - logf(fmaxf(r, 0.04f)) * WIND;
      float arm = powf(0.5f + 0.5f * cosf(2 * phi), 4);
      float edge = 1 - smooth(0.82f, 1.02f, r);
      float bulge = 0.9f * expf(-(r / 0.08f) * (r / 0.08f)) + 0.25f * expf(-r / 0.14f);
      float disc = 1.6f * expf(-r / 0.36f) * edge * (0.08f + 0.6f * arm);
      float mixb = smooth(0.1f, 0.6f, r);   // inner warm -> outer blue
      float *p = acc + (y * TEX + x) * 3;
      p[0] = bulge * 1.0f  + disc * (1.0f - 0.45f * mixb);
      p[1] = bulge * 0.86f + disc * (0.85f - 0.1f * mixb);
      p[2] = bulge * 0.62f + disc * (0.70f + 0.35f * mixb);
    }

  // stars: most on the arms, some scattered in the disc
  for (int i = 0; i < 22000; i++) {
    float r = -0.30f * logf(fmaxf(frand(), 1e-4f));
    if (r > 0.98f || r < 0.03f) continue;
    bool onArm = frand() < 0.72f;
    float th = onArm ? logf(r) * WIND + (frand() < 0.5f ? 0 : 3.14159f) + grand() * 0.32f * (0.6f + r)
                     : frand() * 6.2831853f;
    float x = C + cosf(th) * r * R, y = C + sinf(th) * r * R;
    float b = 0.10f + powf(frand(), 7) * 2.6f;
    float cr, cg, cb;
    if (onArm && frand() < 0.75f) { cr = 0.72f; cg = 0.84f; cb = 1.0f; }   // young blue-white
    else { cr = 1.0f; cg = 0.86f; cb = 0.66f; }                              // older yellow
    splat(acc, x, y, cr * b, cg * b, cb * b);
    if (b > 1.3f) blob(acc, x, y, 0.9f, cr * 0.25f, cg * 0.25f, cb * 0.25f);
  }

  // pink star-forming knots along the arms
  for (int i = 0; i < 70; i++) {
    float r = 0.22f + frand() * 0.62f;
    float th = logf(r) * WIND + (i & 1 ? 3.14159f : 0) + grand() * 0.18f;
    blob(acc, C + cosf(th) * r * R, C + sinf(th) * r * R, 1.1f, 0.55f, 0.16f, 0.32f);
  }

  // dust lanes on the inner edge of each arm
  for (int y = 0; y < TEX; y++)
    for (int x = 0; x < TEX; x++) {
      float dx = x - C, dy = y - C;
      float r = sqrtf(dx * dx + dy * dy) / R;
      float th = atan2f(dy, dx);
      float phi = th - logf(fmaxf(r, 0.04f)) * WIND;
      float dust = powf(0.5f + 0.5f * cosf(2 * phi + 0.75f), 10) * smooth(0.07f, 0.2f, r) * (1 - smooth(0.7f, 1.0f, r));
      float k = 1 - 0.7f * dust;
      float *p = acc + (y * TEX + x) * 3;
      for (int c = 0; c < 3; c++) {
        float v = 1 - expf(-1.9f * p[c] * k);    // tone map (bright: the plexiglass only reflects a little light)
        tex[(y * TEX + x) * 3 + c] = (uint8_t)(fminf(1, v) * 255);
      }
    }
  free(acc);
}

// Tile is wide along the pyramid face (TW) and short toward the center (TH),
// so each galaxy can be big without the 4 copies overlapping.
// Render one tile: rotated by `ang`, tilted so the disc is squashed to `squash` along y.
void renderGalaxyTile(float ang, float squash) {
  const float galR = 90.0f;                    // galaxy radius on screen (px)
  const float s = 88.0f / galR;                // texture px per screen px
  const float ca = cosf(ang) * s, sa = sinf(ang) * s;
  const int32_t TC = (TEX / 2) << 16;
  for (int y = 0; y < TH; y++) {
    float vy = (y - TH / 2 + 0.5f) / squash;
    for (int x = 0; x < TW; x++) {
      float ux = x - TW / 2 + 0.5f;
      uint32_t rr = 0, gg = 0, bb = 0;
      for (int tap = 0; tap < 2; tap++) {      // 2 taps along the squashed axis (less shimmer)
        float v = vy + (tap ? 0.25f : -0.25f) / squash;
        int32_t sx = (int32_t)((ux * ca - v * sa) * 65536.0f) + TC;
        int32_t sy = (int32_t)((ux * sa + v * ca) * 65536.0f) + TC;
        int ix = sx >> 16, iy = sy >> 16;
        if (ix < 0 || iy < 0 || ix >= TEX - 1 || iy >= TEX - 1) continue;
        uint32_t fx = (sx >> 8) & 255, fy = (sy >> 8) & 255;
        const uint8_t *p00 = tex + (iy * TEX + ix) * 3;
        const uint8_t *p10 = p00 + 3, *p01 = p00 + TEX * 3, *p11 = p01 + 3;
        uint32_t w00 = (256 - fx) * (256 - fy), w10 = fx * (256 - fy), w01 = (256 - fx) * fy, w11 = fx * fy;
        rr += p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
        gg += p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
        bb += p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;
      }
      uint32_t r8 = rr >> 17, g8 = gg >> 17, b8 = bb >> 17;
      uint16_t px = ((r8 & 0xF8) << 8) | ((g8 & 0xFC) << 3) | (b8 >> 3);
      tileA[y * TW + x] = (px >> 8) | (px << 8);   // big-endian for the panel
    }
  }
}

// side: 0 bottom, 1 left, 2 top, 3 right. The squashed axis always points at the center.
// Farther from the center = the galaxy floats higher inside a point-down pyramid.
// 188 puts it near the screen edge: as high as this 1.75" screen allows.
void blitTile(int side) {
  int dist = pointUp ? 150 : 188;
  int w, h;
  if (side == 0 || side == 2) { w = TW; h = TH; } else { w = TH; h = TW; }
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      int sx, sy;
      switch (side) {
        case 0: sx = x;          sy = y;          break;
        case 1: sx = y;          sy = TH - 1 - x; break;
        case 2: sx = TW - 1 - x; sy = TH - 1 - y; break;
        default: sx = TW - 1 - y; sy = x;         break;
      }
      tileOut[y * w + x] = tileA[sy * TW + sx];
    }
  int ox = CX - w / 2, oy = CY - h / 2;
  if (side == 0) oy += dist; else if (side == 2) oy -= dist;
  else if (side == 1) ox -= dist; else ox += dist;
  panel->draw16bitBeRGBBitmap(ox, oy, tileOut, w, h);
}

void enterGalaxy() {
  page = 1;
  panel->fillScreen(0x0000);
  lastGalaxyFrame = 0;
}

void galaxyFrame() {
  if (!tex || !tileA || !tileOut) return;
  if (millis() - lastGalaxyFrame < 33) return;   // ~30 fps
  lastGalaxyFrame = millis();
  float ang = millis() / 1000.0f * 0.45f;
  renderGalaxyTile(ang, 0.42f);
  for (int s = 0; s < 4; s++) blitTile(s);
}

// ================= Actions =================
uint8_t pendingRelease = 0;
uint32_t releaseAt = 0;

void sendMediaKey(uint8_t key) {
  if (!bleConnected || !inputMedia) {
    snprintf(actionText, sizeof(actionText), "Not connected - pair HoloWatch on iPhone");
    actionUntil = millis() + 2500;
    return;
  }
  uint8_t report[1] = { key };
  inputMedia->setValue(report, 1);
  inputMedia->notify();
  pendingRelease = 1;
  releaseAt = millis() + 25;
}

void doButton(int i) {
  sendMediaKey(btns[i].key);
  if (bleConnected) {
    snprintf(actionText, sizeof(actionText), "%s", btns[i].name);
    actionUntil = millis() + 1200;
  }
  homeDirty = true;
}

int hitButton(int x, int y) {
  for (int i = 0; i < 5; i++) {
    int dx = x - btns[i].x, dy = y - btns[i].y, r = btns[i].r + 10;
    if (dx * dx + dy * dy <= r * r) return i;
  }
  return -1;
}

// ================= Touch: taps + swipes =================
bool tDown = false;
int16_t tsx, tsy, tlx, tly;
uint32_t tStart = 0, tLastSeen = 0, lastPoll = 0;

void pollTouch() {
  if (!touchReady || millis() - lastPoll < 12) return;
  lastPoll = millis();
  int16_t x[1], y[1];
  uint8_t n = touch.getPoint(x, y, 1);
  if (n > 0) {
    tLastSeen = millis();
    if (!tDown) {
      tDown = true; tsx = tlx = x[0]; tsy = tly = y[0]; tStart = millis();
      if (page == 0) { pressedBtn = hitButton(tsx, tsy); if (pressedBtn >= 0) homeDirty = true; }
    } else { tlx = x[0]; tly = y[0]; }
    // finger slid far: it's a swipe, drop the highlight
    if (pressedBtn >= 0 && (abs(tlx - tsx) > 40 || abs(tly - tsy) > 40)) { pressedBtn = -1; homeDirty = true; }
    return;
  }
  if (tDown && millis() - tLastSeen > 40) {   // released
    tDown = false;
    int dx = tlx - tsx, dy = tly - tsy;
    if (abs(dx) > 70 && abs(dx) > abs(dy)) {            // swipe
      if (dx < 0 && page == 0) enterGalaxy();
      else if (dx > 0 && page == 1) { page = 0; homeDirty = true; }
    } else if (abs(dx) < 30 && abs(dy) < 30) {          // tap
      if (page == 0 && pressedBtn >= 0) doButton(pressedBtn);
      else if (page == 1) { pointUp = !pointUp; panel->fillScreen(0x0000); }
    }
    if (pressedBtn >= 0) { pressedBtn = -1; homeDirty = true; }
  }
}

// Wrist flick = next / previous (home screen only)
float lastAx = 0;
uint32_t lastGestureMs = 0;
void handleGesture() {
  if (!imuReady || page != 0 || !qmi.getDataReady()) return;
  IMUdata acc;
  if (!qmi.getAccelerometer(acc.x, acc.y, acc.z)) return;
  float ax = acc.x;
  uint32_t now = millis();
  if (now - lastGestureMs > 800) {
    float d = ax - lastAx;
    if (d > 1.2f && fabsf(ax) > 0.8f) { lastGestureMs = now; doButton(2); }
    else if (d < -1.2f && fabsf(ax) > 0.8f) { lastGestureMs = now; doButton(0); }
  }
  lastAx = ax;
}

// ================= Network task (core 0) =================
void showUpdateScreen(const char *line) {
  panel->fillScreen(0x0000);
  textC(panel, "Updating", CX, 200, u8g2_font_helvB18_tf, C_ICE);
  textC(panel, line, CX, 236, u8g2_font_helvR12_tf, C_MUTED);
  textC(panel, "Don't unplug", CX, 300, u8g2_font_helvR10_tf, C_MUTED);
}

void checkForUpdate() {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client;
  client.setInsecure();   // prototype: skips certificate check (tighten before selling)
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(8000);
  if (!http.begin(client, VERSION_URL)) return;
  if (http.GET() != 200) { http.end(); return; }
  int latest = http.getString().toInt();
  http.end();
  if (latest <= FW_VERSION) return;

  updating = true;
  for (int i = 0; i < 100 && !loopPaused; i++) vTaskDelay(pdMS_TO_TICKS(10));
  panel->setBrightness(200);
  char buf[32];
  snprintf(buf, sizeof(buf), "v%d -> v%d", FW_VERSION, latest);
  showUpdateScreen(buf);
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(true);
  httpUpdate.onProgress([](int cur, int total) {
    if (total <= 0) return;
    int w = 300, x = (SW - w) / 2, y = 256;
    panel->drawRoundRect(x, y, w, 14, 7, C_CARD);
    panel->fillRoundRect(x + 2, y + 2, (int)((long)(w - 4) * cur / total), 10, 5, C_BLUE);
  });
  if (httpUpdate.update(client, FIRMWARE_URL) == HTTP_UPDATE_FAILED) {
    showUpdateScreen("Update failed - will retry");
    vTaskDelay(pdMS_TO_TICKS(1500));
    if (page == 1) panel->fillScreen(0x0000);
    homeDirty = true;
    updating = false;
  }
}

void netTask(void *) {
  WiFi.mode(WIFI_STA);
  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(0);       // keep the setup hotspot up until Wi-Fi is set
  wm.setConnectTimeout(10);
  wm.autoConnect("HoloWatch-Setup", apPass);
  uint32_t lastCheck = 0;
  bool timeStarted = false;
  for (;;) {
    if (!wifiReady) {
      wm.process();
      if (WiFi.status() == WL_CONNECTED) {
        wifiReady = true;
        homeDirty = true;
        lastCheck = millis() - CHECK_EVERY_MS + 3000;
      }
    } else {
      if (!timeStarted) { configTzTime(TIMEZONE, "pool.ntp.org", "time.nist.gov"); timeStarted = true; }
      if (WiFi.status() != WL_CONNECTED && wifiReady) { /* stays "ready"; WiFi reconnects on its own */ }
      if (millis() - lastCheck > CHECK_EVERY_MS) { lastCheck = millis(); checkForUpdate(); }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ================= BLE =================
void setupBle() {
  BLEDevice::init("HoloWatch");
  BLEServer *server = BLEDevice::createServer();
  server->setCallbacks(new BleCallbacks());
  hid = new BLEHIDDevice(server);
  inputMedia = hid->inputReport(REPORT_ID_MEDIA);
  hid->manufacturer()->setValue("Nova");
  hid->pnp(0x02, 0xe502, 0xa111, 0x0210);
  hid->hidInfo(0x00, 0x01);
  BLESecurity *sec = new BLESecurity();
  sec->setAuthenticationMode(ESP_LE_AUTH_BOND);
  hid->reportMap((uint8_t *)reportMap, sizeof(reportMap));
  hid->startServices();
  BLEAdvertising *adv = server->getAdvertising();
  adv->setAppearance(HID_KEYBOARD);
  adv->addServiceUUID(hid->hidService()->getUUID());
  adv->setScanResponse(true);
  adv->start();
}

// ================= Setup / loop =================
void setup() {
  Serial.begin(115200);
  Wire.begin(IIC_SDA, IIC_SCL);

  if (!panel->begin()) Serial.println("display begin failed");
  panel->fillScreen(0x0000);
  panel->setBrightness(255);

  C_BG = 0x0000;
  C_WHITE = panel->color565(255, 255, 255);
  C_BLUE  = panel->color565(43, 127, 255);
  C_ICE   = panel->color565(170, 212, 255);
  C_MUTED = panel->color565(125, 139, 166);
  C_CARD  = panel->color565(16, 26, 50);
  C_RING  = panel->color565(45, 70, 120);
  C_GREEN = panel->color565(61, 220, 132);
  C_AMBER = panel->color565(255, 190, 70);
  C_RED   = panel->color565(255, 80, 80);
  C_OFF   = panel->color565(48, 56, 78);

  textC(panel, "HoloWatch", CX, 230, u8g2_font_helvB18_tf, C_ICE);

  pmuReady = PMU.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (pmuReady) {
    PMU.disableTSPinMeasure();
    PMU.setPowerKeyPressOffTime(XPOWERS_POWEROFF_4S);
    PMU.setPowerKeyPressOnTime(XPOWERS_POWERON_128MS);
    PMU.enableDC1(); PMU.enableDC2(); PMU.enableDC3();
    PMU.enableDC4(); PMU.enableDC5();
    PMU.enableALDO1(); PMU.enableALDO2(); PMU.enableALDO3(); PMU.enableALDO4();
    PMU.enableBLDO1(); PMU.enableBLDO2();
    PMU.enableBattDetection();
    PMU.enableBattVoltageMeasure();
    PMU.enableVbusVoltageMeasure();
    PMU.enableSystemVoltageMeasure();
    PMU.enableGauge();
    PMU.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    PMU.clearIrqStatus();
    PMU.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ);
  }

  imuReady = qmi.begin(Wire, QMI8658_L_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (imuReady) {
    qmi.configAccelerometer(SensorQMI8658::ACC_RANGE_4G, SensorQMI8658::ACC_ODR_125Hz, SensorQMI8658::LPF_MODE_0);
    qmi.enableAccelerometer();
  }

  pinMode(TP_RESET, OUTPUT);
  digitalWrite(TP_RESET, LOW);  delay(30);
  digitalWrite(TP_RESET, HIGH); delay(50);
  touch.setPins(TP_RESET, TP_INT);
  touchReady = touch.begin(Wire, CST92XX_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (touchReady) {
    touch.setMaxCoordinates(LCD_WIDTH, LCD_HEIGHT);
    touch.setMirrorXY(true, true);
  }
  Wire.setClock(400000);

  cv = new Arduino_Canvas(SW, SH, panel);
  cv->begin(GFX_SKIP_OUTPUT_BEGIN);

  // galaxy buffers + texture (painted once, ~0.3s)
  tileA = (uint16_t *)ps_malloc(TW * TH * 2);
  tileOut = (uint16_t *)heap_caps_malloc(TW * TH * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!tileOut) tileOut = (uint16_t *)ps_malloc(TW * TH * 2);
  buildGalaxyTexture();

  uint64_t mac = ESP.getEfuseMac();
  snprintf(apPass, sizeof(apPass), "%08lu", (unsigned long)(10000000UL + (uint32_t)(mac % 90000000ULL)));

  setupBle();
  readBattery();
  lastBattRead = millis();
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
  homeDirty = true;
}

void loop() {
  if (updating) { loopPaused = true; delay(20); return; }
  loopPaused = false;

  // release the media key shortly after pressing it
  if (pendingRelease && millis() >= releaseAt) {
    pendingRelease = 0;
    uint8_t rel[1] = { 0 };
    if (inputMedia) { inputMedia->setValue(rel, 1); inputMedia->notify(); }
  }

  // PWR button (checked 10x per second)
  static uint32_t lastPmu = 0;
  if (pmuReady && millis() - lastPmu > 100) {
    lastPmu = millis();
    PMU.getIrqStatus();
    if (PMU.isPekeyShortPressIrq()) {
      displayOn = !displayOn;
      panel->setBrightness(displayOn ? 255 : 0);
      if (displayOn) { if (page == 0) homeDirty = true; else panel->fillScreen(0x0000); }
    }
    PMU.clearIrqStatus();
  }

  if (!displayOn) { delay(30); return; }

  pollTouch();

  if (page == 0) {
    handleGesture();
    // battery every 5 s, clock once a minute, status changes right away
    if (millis() - lastBattRead > 5000) {
      lastBattRead = millis();
      int p = battPct; bool c = battChg;
      readBattery();
      if (p != battPct || c != battChg) homeDirty = true;
    }
    struct tm t;
    bool have = getLocalTime(&t, 0);
    if ((have && t.tm_min != lastMinuteDrawn) || (!have && lastMinuteDrawn != -1)) homeDirty = true;
    if (bleConnected != lastBle || wifiReady != lastWifi) { lastBle = bleConnected; lastWifi = wifiReady; homeDirty = true; }
    if (actionUntil && millis() > actionUntil) { actionUntil = 0; actionText[0] = 0; homeDirty = true; }
    if (homeDirty) renderHome();
    delay(2);
  } else {
    galaxyFrame();
    delay(1);
  }
}
