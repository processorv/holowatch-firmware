// HoloWatch firmware - Waveshare ESP32-S3-Touch-AMOLED-1.75
//
// Pages (swipe left / right):
//   0 Clock      - time + date (NTP over Wi-Fi), now-playing ticker
//   1 Now Playing- song title / artist / album art / progress / controls (iPhone via Apple Media Service)
//   2 Hologram   - 4-way glowing orbs for the pyramid (tap to switch point-down / point-up layout)
//   3 Settings   - status, brightness (tap), version
// Now Playing gestures: tap left = previous, middle = play/pause, right = next,
//                       swipe up = volume up, swipe down = volume down.
//
// Album art: the iPhone does not send artwork over Bluetooth, so the watch looks the
// song up on the iTunes Search API over Wi-Fi and downloads the cover.
//
// Wi-Fi setup: hotspot "HoloWatch-Setup", password shown on the watch screen.
// Updates: checks this repo's newest GitHub Release every minute and installs it.
// PWR button: short press = screen on/off, hold 4s = power off.

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <time.h>
#include <NimBLEDevice.h>
#include <JPEGDEC.h>
#include "Arduino_GFX_Library.h"
#include "TouchDrvCSTXXX.hpp"
#include "pin_config.h"   // defines XPOWERS_CHIP_AXP2101, so it must come before XPowersLib
#include "XPowersLib.h"
#include "version.h"

// ================= Settings =================
#define REPO "processorv/holowatch-firmware"
const char *VERSION_URL  = "https://github.com/" REPO "/releases/latest/download/version.txt";
const char *FIRMWARE_URL = "https://github.com/" REPO "/releases/latest/download/firmware.bin";
const uint32_t CHECK_EVERY_MS = 60UL * 1000UL;   // check for updates every minute
const char *TIMEZONE = "CST6CDT,M3.2.0,M11.1.0";   // US Central

// Touch is mirrored on both axes by the driver (setMirrorXY) to match this panel.
// If touches still land mirrored, flip these and push an update.
const bool TOUCH_FLIP_X = false;
const bool TOUCH_FLIP_Y = false;

// ================= Colors (RGB565) =================
#define C_BLACK   0x0000
#define C_WHITE   0xFFFF
#define C_BLUE    0x2B7F   // bright blue
#define C_CYAN    0x5EFF   // pale blue
#define C_DIM     0x4208   // dark gray
#define C_GRAY    0x8C51
#define C_GREEN   0x47E8

// ================= Display =================
const int W = 466, H = 466, CX = 233, CY = 233;
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *panel = new Arduino_CO5300(
  bus, LCD_RESET, 0 /* rotation */, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);
Arduino_Canvas *gfx = nullptr;   // full-screen framebuffer in PSRAM (no flicker)

// ================= Touch / power =================
TouchDrvCST92xx touch;
bool touchOk = false;
XPowersPMU PMU;
bool pmuReady = false;
bool displayOn = true;

// ================= Shared state =================
portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;

char trackTitle[96]  = "";
char trackArtist[96] = "";
char trackAlbum[96]  = "";
float trackDuration = 0;        // seconds
int   playState = 0;            // 0 paused, 1 playing
float playRate = 0;
float playElapsed = 0;          // seconds at playInfoAt
uint32_t playInfoAt = 0;
float phoneVolume = -1;
volatile bool trackChanged = false;

volatile bool bleConnected = false;
volatile bool bleSecure = false;
volatile bool amsReady = false;
volatile bool amsSetupPending = false;
uint16_t peerHandle = 0;
NimBLEServer *bleServer = nullptr;
NimBLERemoteCharacteristic *amsRemote = nullptr;

// album art: 200 x 200 RGB565 in PSRAM
const int ART = 200;
uint16_t *artBuf = nullptr;
volatile bool artReady = false;
volatile bool artWanted = false;
char artQuery[200] = "";

// Wi-Fi / updates
WiFiManager wm;
char apPass[12];
volatile bool wifiReady = false;
volatile bool updating = false;
volatile int updCur = 0, updTotal = 0;
char updText[32] = "";
char wifiNote[48] = "";

// UI
int page = 0;
const int PAGES = 4;
int brightness = 255;
bool holoPointUp = false;
uint32_t toastUntil = 0;
char toast[32] = "";

// ================= Helpers =================
void safeCopy(char *dst, size_t n, const uint8_t *src, size_t len) {
  // keep printable ASCII only (built-in font)
  size_t j = 0;
  for (size_t i = 0; i < len && j < n - 1; i++) {
    uint8_t c = src[i];
    if (c >= 32 && c < 127) dst[j++] = c;
    else if (c >= 0xC0) dst[j++] = '?';   // start of a multi-byte character
  }
  dst[j] = 0;
}

void showToast(const char *s) {
  strncpy(toast, s, sizeof(toast) - 1);
  toastUntil = millis() + 1200;
}

void textCentered(const char *s, int y, uint8_t size, uint16_t color, int xo, int maxChars = 0) {
  char buf[64];
  strncpy(buf, s, sizeof(buf) - 1); buf[sizeof(buf) - 1] = 0;
  if (maxChars > 0 && (int)strlen(buf) > maxChars) {
    buf[maxChars - 2] = '.'; buf[maxChars - 1] = '.'; buf[maxChars] = 0;
  }
  int w = strlen(buf) * 6 * size;
  gfx->setTextSize(size);
  gfx->setTextColor(color);
  gfx->setCursor(xo + (W - w) / 2, y);
  gfx->print(buf);
}

float currentElapsed() {
  float e = playElapsed;
  if (playState == 1) e += playRate * (millis() - playInfoAt) / 1000.0f;
  if (trackDuration > 0 && e > trackDuration) e = trackDuration;
  if (e < 0) e = 0;
  return e;
}

void fmtTime(float s, char *out) {
  int t = (int)s;
  sprintf(out, "%d:%02d", t / 60, t % 60);
}

// ================= Apple Media Service (BLE) =================
static NimBLEUUID AMS_SVC("89D3502B-0F36-433A-8EF4-C502AD55F8DC");
static NimBLEUUID AMS_RC ("9B3C81D8-57B1-4A8A-B8DF-0E56F7CA51C2");
static NimBLEUUID AMS_EU ("2F7CABCE-808D-411F-9A0C-BB92BA96C102");

enum { AMS_PLAY = 0, AMS_PAUSE = 1, AMS_TOGGLE = 2, AMS_NEXT = 3, AMS_PREV = 4, AMS_VOL_UP = 5, AMS_VOL_DOWN = 6 };

void amsCommand(uint8_t cmd) {
  if (amsReady && amsRemote) amsRemote->writeValue(&cmd, 1, true);
}

void onEntityUpdate(NimBLERemoteCharacteristic *ch, uint8_t *d, size_t len, bool isNotify) {
  if (len < 3) return;
  uint8_t ent = d[0], attr = d[1];
  const uint8_t *v = d + 3;
  size_t vl = len - 3;
  char tmp[96];
  safeCopy(tmp, sizeof(tmp), v, vl);

  portENTER_CRITICAL(&stateMux);
  if (ent == 2) {                 // Track
    if (attr == 0) { strcpy(trackArtist, tmp); trackChanged = true; }
    else if (attr == 1) strcpy(trackAlbum, tmp);
    else if (attr == 2) { strcpy(trackTitle, tmp); trackChanged = true; }
    else if (attr == 3) trackDuration = atof(tmp);
  } else if (ent == 0) {          // Player
    if (attr == 1) {              // "state,rate,elapsed"
      int st = 0; float rate = 0, el = 0;
      sscanf(tmp, "%d,%f,%f", &st, &rate, &el);
      playState = (st == 1) ? 1 : 0;
      playRate = rate; playElapsed = el; playInfoAt = millis();
    } else if (attr == 2) {
      phoneVolume = atof(tmp);
    }
  }
  portEXIT_CRITICAL(&stateMux);
}

class ServerCB : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *s, NimBLEConnInfo &info) override {
    bleConnected = true;
    bleSecure = false;
    amsReady = false;
    peerHandle = info.getConnHandle();
    NimBLEDevice::startSecurity(info.getConnHandle());
  }
  void onDisconnect(NimBLEServer *s, NimBLEConnInfo &info, int reason) override {
    bleConnected = false;
    bleSecure = false;
    amsReady = false;
    amsRemote = nullptr;
    NimBLEDevice::startAdvertising();
  }
  void onAuthenticationComplete(NimBLEConnInfo &info) override {
    if (info.isEncrypted()) {
      bleSecure = true;
      amsSetupPending = true;
    }
  }
};

void setupAMS() {
  amsSetupPending = false;
  if (!bleConnected || !bleServer) return;
  NimBLEConnInfo info = bleServer->getPeerInfoByHandle(peerHandle);
  NimBLEClient *client = bleServer->getClient(info);
  if (!client) return;
  NimBLERemoteService *svc = client->getService(AMS_SVC);
  if (!svc) { Serial.println("AMS service not found"); return; }
  NimBLERemoteCharacteristic *rc = svc->getCharacteristic(AMS_RC);
  NimBLERemoteCharacteristic *eu = svc->getCharacteristic(AMS_EU);
  if (!rc || !eu) { Serial.println("AMS characteristics missing"); return; }
  rc->subscribe(true, nullptr);
  if (!eu->subscribe(true, onEntityUpdate)) { Serial.println("AMS subscribe failed"); return; }
  uint8_t trackAttrs[]  = {2, 0, 1, 2, 3};   // Track: artist, album, title, duration
  uint8_t playerAttrs[] = {0, 1, 2};         // Player: playback info, volume
  eu->writeValue(trackAttrs, sizeof(trackAttrs), true);
  eu->writeValue(playerAttrs, sizeof(playerAttrs), true);
  amsRemote = rc;
  amsReady = true;
  Serial.println("AMS ready");
}

void startBLE() {
  NimBLEDevice::init("HoloWatch");
  NimBLEDevice::setMTU(247);
  NimBLEDevice::setSecurityAuth(true, false, true);          // bond, no MITM, secure connections
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  bleServer = NimBLEDevice::createServer();
  bleServer->setCallbacks(new ServerCB());
  bleServer->advertiseOnDisconnect(true);

  // Advertise and "solicit" Apple's notification (ANCS) + media (AMS) services.
  // iPhones list an accessory in Settings > Bluetooth when it solicits ANCS.
  NimBLEAdvertisementData adv;
  adv.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  // AD type 0x15 = 128-bit service solicitation UUIDs (little-endian): ANCS 7905F431-B5CE-4E99-A40F-4B1E122D00D0
  uint8_t ancs[18] = {17, 0x15,
    0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4, 0x99, 0x4E, 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79};
  adv.addData(ancs, sizeof(ancs));
  adv.setAppearance(0x00C1);   // "Watch: sports watch" icon on the phone

  NimBLEAdvertisementData scan;
  scan.setName("HoloWatch");
  // AMS 89D3502B-0F36-433A-8EF4-C502AD55F8DC
  uint8_t ams[18] = {17, 0x15,
    0xDC, 0xF8, 0x55, 0xAD, 0x02, 0xC5, 0xF4, 0x8E, 0x3A, 0x43, 0x36, 0x0F, 0x2B, 0x50, 0xD3, 0x89};
  scan.addData(ams, sizeof(ams));

  NimBLEAdvertising *a = NimBLEDevice::getAdvertising();
  a->setAdvertisementData(adv);
  a->setScanResponseData(scan);
  a->start();
}

// ================= Album art (Wi-Fi) =================
JPEGDEC jpeg;

int artDraw(JPEGDRAW *p) {
  for (int row = 0; row < p->iHeight; row++) {
    int y = p->y + row;
    if (y >= ART) break;
    for (int col = 0; col < p->iWidth; col++) {
      int x = p->x + col;
      if (x >= ART) break;
      artBuf[y * ART + x] = p->pPixels[row * p->iWidth + col];
    }
  }
  return 1;
}

void urlEncode(const char *in, char *out, size_t n) {
  const char *hex = "0123456789ABCDEF";
  size_t j = 0;
  for (; *in && j + 4 < n; in++) {
    char c = *in;
    if (isalnum((unsigned char)c)) out[j++] = c;
    else if (c == ' ') out[j++] = '+';
    else { out[j++] = '%'; out[j++] = hex[(c >> 4) & 15]; out[j++] = hex[c & 15]; }
  }
  out[j] = 0;
}

void fetchArt() {
  artWanted = false;
  if (!wifiReady || WiFi.status() != WL_CONNECTED || artQuery[0] == 0) return;

  char enc[400];
  urlEncode(artQuery, enc, sizeof(enc));
  String url = String("https://itunes.apple.com/search?entity=song&limit=1&term=") + enc;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) return;
  if (http.GET() != 200) { http.end(); return; }
  String body = http.getString();
  http.end();

  int k = body.indexOf("\"artworkUrl100\":\"");
  if (k < 0) { artReady = false; return; }
  k += 17;
  int e = body.indexOf('"', k);
  String art = body.substring(k, e);
  art.replace("100x100bb", "200x200bb");

  if (!http.begin(client, art)) return;
  if (http.GET() != 200) { http.end(); return; }
  const size_t MAXJ = 120 * 1024;
  uint8_t *jbuf = (uint8_t *)ps_malloc(MAXJ);
  if (!jbuf) { http.end(); return; }
  WiFiClient *s = http.getStreamPtr();
  size_t got = 0;
  uint32_t t0 = millis();
  while (http.connected() && got < MAXJ && millis() - t0 < 8000) {
    size_t avail = s->available();
    if (avail) got += s->readBytes(jbuf + got, min(avail, MAXJ - got));
    else delay(5);
    int total = http.getSize();
    if (total > 0 && (int)got >= total) break;
  }
  http.end();

  if (got > 0 && jpeg.openRAM(jbuf, got, artDraw)) {
    jpeg.setPixelType(RGB565_LITTLE_ENDIAN);
    memset(artBuf, 0, ART * ART * 2);
    jpeg.decode(0, 0, 0);
    jpeg.close();
    artReady = true;
  }
  free(jbuf);
}

// ================= Self-update =================
void checkForUpdate() {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure client;
  client.setInsecure();   // prototype: skips certificate check (tighten before selling)
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(8000);
  if (!http.begin(client, VERSION_URL)) return;
  int code = http.GET();
  if (code != 200) { http.end(); return; }
  int latest = http.getString().toInt();
  http.end();
  if (latest <= FW_VERSION) return;

  snprintf(updText, sizeof(updText), "v%d -> v%d", FW_VERSION, latest);
  updCur = 0; updTotal = 0;
  updating = true;
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(true);
  httpUpdate.onProgress([](int cur, int total) { updCur = cur; updTotal = total; });
  if (httpUpdate.update(client, FIRMWARE_URL) == HTTP_UPDATE_FAILED) {
    snprintf(updText, sizeof(updText), "Update failed");
    delay(2000);
    updating = false;
  }
}

// Background network task: Wi-Fi portal, clock sync, album art, updates
void netTask(void *) {
  uint64_t mac = ESP.getEfuseMac();
  snprintf(apPass, sizeof(apPass), "%08lu", (unsigned long)(10000000UL + (uint32_t)(mac % 90000000ULL)));

  WiFi.mode(WIFI_STA);
  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(0);
  if (!wm.autoConnect("HoloWatch-Setup", apPass)) {
    snprintf(wifiNote, sizeof(wifiNote), "Join HoloWatch-Setup  pw %s", apPass);
  }
  uint32_t lastCheck = 0;
  bool timeStarted = false;
  for (;;) {
    if (!wifiReady) {
      wm.process();
      if (WiFi.status() == WL_CONNECTED) {
        wifiReady = true;
        wifiNote[0] = 0;
        lastCheck = millis() - CHECK_EVERY_MS + 3000;   // check for updates right away
      }
    } else {
      if (!timeStarted) { configTzTime(TIMEZONE, "pool.ntp.org", "time.nist.gov"); timeStarted = true; }
      if (artWanted) fetchArt();
      if (millis() - lastCheck > CHECK_EVERY_MS) { lastCheck = millis(); checkForUpdate(); }
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// ================= Pages =================
void drawPageDots() {
  for (int i = 0; i < PAGES; i++) {
    int x = CX - (PAGES - 1) * 9 + i * 18;
    if (i == page) gfx->fillCircle(x, 440, 5, C_CYAN);
    else gfx->fillCircle(x, 440, 3, C_DIM);
  }
}

void drawClock(int xo) {
  struct tm t;
  char hm[8] = "--:--", date[32] = "", ap[3] = "";
  if (getLocalTime(&t, 0)) {
    int h = t.tm_hour % 12; if (h == 0) h = 12;
    sprintf(hm, "%d:%02d", h, t.tm_min);
    strcpy(ap, t.tm_hour < 12 ? "AM" : "PM");
    strftime(date, sizeof(date), "%a %b %d", &t);
  }
  textCentered(hm, 150, 9, C_WHITE, xo);
  textCentered(ap, 235, 3, C_BLUE, xo);
  textCentered(date, 280, 3, C_GRAY, xo);

  // status icons
  gfx->fillCircle(xo + CX - 30, 75, 6, bleConnected ? C_BLUE : C_DIM);
  gfx->fillCircle(xo + CX + 30, 75, 6, wifiReady ? C_GREEN : C_DIM);
  textCentered("BT        WiFi", 90, 1, C_GRAY, xo);

  if (trackTitle[0]) {
    textCentered(playState ? "Now playing" : "Paused", 345, 2, C_BLUE, xo);
    textCentered(trackTitle, 372, 2, C_WHITE, xo, 26);
  } else if (wifiNote[0]) {
    textCentered("Wi-Fi setup:", 345, 2, C_BLUE, xo);
    textCentered(wifiNote, 372, 2, C_WHITE, xo, 30);
  }
}

void drawNowPlaying(int xo) {
  int ax = xo + CX - ART / 2, ay = 55;
  if (artReady) {
    gfx->draw16bitRGBBitmap(ax, ay, artBuf, ART, ART);
  } else {
    gfx->drawRoundRect(ax, ay, ART, ART, 16, C_DIM);
    gfx->fillCircle(ax + 115, ay + 125, 22, C_BLUE);      // simple music note
    gfx->fillRect(ax + 131, ay + 55, 6, 72, C_BLUE);
    gfx->fillRect(ax + 131, ay + 55, 34, 10, C_BLUE);
  }

  if (!bleConnected) {
    textCentered("Not connected", 280, 2, C_WHITE, xo);
    textCentered("iPhone: Settings > Bluetooth", 310, 1, C_GRAY, xo);
    textCentered("tap HoloWatch to pair", 325, 1, C_GRAY, xo);
  } else if (!amsReady) {
    textCentered("Connecting to music...", 290, 2, C_GRAY, xo);
  } else {
    textCentered(trackTitle[0] ? trackTitle : "Nothing playing", 270, 2, C_WHITE, xo, 30);
    textCentered(trackArtist, 298, 2, C_GRAY, xo, 30);

    // progress bar
    float el = currentElapsed();
    int bx = xo + 108, bw = 250, by = 330;
    gfx->fillRoundRect(bx, by, bw, 6, 3, C_DIM);
    if (trackDuration > 0) gfx->fillRoundRect(bx, by, (int)(bw * el / trackDuration), 6, 3, C_BLUE);
    char a[12], b[12];
    fmtTime(el, a); fmtTime(trackDuration, b);
    gfx->setTextSize(1); gfx->setTextColor(C_GRAY);
    gfx->setCursor(bx, by + 12); gfx->print(a);
    gfx->setCursor(bx + bw - strlen(b) * 6, by + 12); gfx->print(b);
  }

  // controls: prev | play/pause | next
  int y = 385;
  uint16_t c = amsReady ? C_WHITE : C_DIM;
  int px = xo + CX - 95;   // previous
  gfx->fillTriangle(px + 10, y - 14, px + 10, y + 14, px - 10, y, c);
  gfx->fillRect(px - 14, y - 14, 4, 28, c);
  int nx = xo + CX + 95;   // next
  gfx->fillTriangle(nx - 10, y - 14, nx - 10, y + 14, nx + 10, y, c);
  gfx->fillRect(nx + 10, y - 14, 4, 28, c);
  gfx->fillCircle(xo + CX, y, 30, amsReady ? C_BLUE : C_DIM);
  if (playState) {
    gfx->fillRect(xo + CX - 10, y - 12, 7, 24, C_WHITE);
    gfx->fillRect(xo + CX + 3, y - 12, 7, 24, C_WHITE);
  } else {
    gfx->fillTriangle(xo + CX - 8, y - 13, xo + CX - 8, y + 13, xo + CX + 13, y, C_WHITE);
  }
}

uint16_t holoColor(float k, float bright) {   // k: 0 = outer edge, 1 = core
  float r, g, b;
  if (k < 0.5f) { float t = k / 0.5f; r = 0; g = 20 * (1 - t) + 90 * t; b = 140 * (1 - t) + 255 * t; }
  else { float t = (k - 0.5f) / 0.5f; r = 170 * t; g = 90 * (1 - t) + 220 * t; b = 255; }
  float s = bright * (0.25f + 0.75f * k);
  return gfx->color565((uint8_t)fminf(255.0f, r * s), (uint8_t)fminf(255.0f, g * s), (uint8_t)fminf(255.0f, b * s));
}

void drawHologram(int xo) {
  int orbDist = holoPointUp ? 160 : 110;
  int orbR = holoPointUp ? 34 : 40;
  float t = millis() / 1000.0f;
  float pulse = 0.75f + 0.25f * sinf(t * 2.0f);
  float a = t * 1.6f;
  for (int i = 0; i < 4; i++) {
    float th = i * PI / 2.0f;
    float ux = cosf(th), uy = sinf(th), vx = -uy, vy = ux;
    float ox = xo + CX + ux * orbDist, oy = CY + uy * orbDist;
    for (int L = 9; L >= 1; L--) gfx->fillCircle(ox, oy, orbR * L / 9, holoColor(1.0f - L / 9.0f, pulse));
    float mx = cosf(a) * orbR * 1.8f;
    float my = sinf(a) * orbR * 0.45f * (holoPointUp ? -1 : 1);   // point-up mirrors the image
    gfx->fillCircle(ox + vx * mx + ux * my, oy + vy * mx + uy * my, (sinf(a) > 0) ? 7 : 4, gfx->color565(120, 180, 255));
  }
}

void drawSettings(int xo) {
  char b[48];
  textCentered("Settings", 70, 3, C_BLUE, xo);
  snprintf(b, sizeof(b), "Firmware v%d", FW_VERSION);
  textCentered(b, 125, 2, C_WHITE, xo);
  snprintf(b, sizeof(b), "Bluetooth: %s", amsReady ? "music linked" : bleConnected ? "connected" : "waiting");
  textCentered(b, 160, 2, C_WHITE, xo);
  if (wifiReady) snprintf(b, sizeof(b), "Wi-Fi: %s", WiFi.SSID().c_str());
  else snprintf(b, sizeof(b), "Wi-Fi: setup needed");
  textCentered(b, 195, 2, C_WHITE, xo, 30);
  if (!wifiReady) {
    snprintf(b, sizeof(b), "Join HoloWatch-Setup");
    textCentered(b, 225, 2, C_GRAY, xo);
    snprintf(b, sizeof(b), "Password: %s", apPass);
    textCentered(b, 250, 2, C_GRAY, xo);
  }
  snprintf(b, sizeof(b), "Brightness %d%%", brightness * 100 / 255);
  gfx->drawRoundRect(xo + CX - 130, 290, 260, 50, 14, C_BLUE);
  textCentered(b, 307, 2, C_WHITE, xo);
  textCentered("tap to change", 350, 1, C_GRAY, xo);
}

void drawPage(int p, int xo) {
  switch (p) {
    case 0: drawClock(xo); break;
    case 1: drawNowPlaying(xo); break;
    case 2: drawHologram(xo); break;
    case 3: drawSettings(xo); break;
  }
}

void render(int xoCurrent = 0, int other = -1, int xoOther = 0) {
  gfx->fillScreen(C_BLACK);
  drawPage(page, xoCurrent);
  if (other >= 0) drawPage(other, xoOther);
  if (page != 2 || other >= 0) drawPageDots();
  if (millis() < toastUntil) {
    gfx->fillRoundRect(CX - 90, 20, 180, 34, 12, C_DIM);
    textCentered(toast, 30, 2, C_WHITE, 0);
  }
  gfx->flush();
}

void renderUpdating() {
  gfx->fillScreen(C_BLACK);
  textCentered("Updating...", 170, 3, C_CYAN, 0);
  textCentered(updText, 230, 2, C_WHITE, 0);
  textCentered("don't unplug", 262, 2, C_GRAY, 0);
  if (updTotal > 0) {
    int w = 300, x = (W - w) / 2;
    gfx->drawRect(x, 300, w, 14, C_WHITE);
    gfx->fillRect(x + 2, 302, (long)(w - 4) * updCur / updTotal, 10, C_CYAN);
  }
  gfx->flush();
}

void slideTo(int newPage, int dir) {   // dir: +1 = going right (content moves left)
  const int STEPS = 7;
  for (int s = 1; s <= STEPS; s++) {
    float f = (float)s / STEPS;
    f = 1 - (1 - f) * (1 - f);            // ease out
    int off = (int)(W * f);
    render(-dir * off, newPage, dir * (W - off));
  }
  page = newPage;
}

// ================= Touch & gestures =================
bool readTouch(int &x, int &y) {
  if (!touchOk) return false;
  int16_t tx[1], ty[1];
  if (touch.getPoint(tx, ty, 1) == 0) return false;
  x = TOUCH_FLIP_X ? (W - 1 - tx[0]) : tx[0];
  y = TOUCH_FLIP_Y ? (H - 1 - ty[0]) : ty[0];
  return true;
}

bool fingerDown = false;
int downX, downY, lastX, lastY;
uint32_t downAt;

void onTap(int x, int y) {
  if (page == 1) {
    if (y > 330) {
      if (x < CX - 55) { amsCommand(AMS_PREV); showToast("Previous"); }
      else if (x > CX + 55) { amsCommand(AMS_NEXT); showToast("Next"); }
      else { amsCommand(AMS_TOGGLE); }
    } else {
      amsCommand(AMS_TOGGLE);
    }
  } else if (page == 2) {
    holoPointUp = !holoPointUp;
    showToast(holoPointUp ? "Point-up" : "Point-down");
  } else if (page == 3) {
    brightness = brightness >= 255 ? 64 : brightness >= 191 ? 255 : brightness + 64;
    if (brightness > 255) brightness = 255;
    panel->setBrightness(brightness);
  }
}

void onSwipe(int dx, int dy) {
  if (abs(dx) > abs(dy)) {
    if (dx < 0) slideTo((page + 1) % PAGES, +1);
    else slideTo((page + PAGES - 1) % PAGES, -1);
  } else if (page == 1) {
    if (dy < 0) { amsCommand(AMS_VOL_UP); showToast("Volume +"); }
    else { amsCommand(AMS_VOL_DOWN); showToast("Volume -"); }
  }
}

void handleTouch() {
  int x, y;
  bool down = readTouch(x, y);
  if (down && !fingerDown) {
    fingerDown = true; downX = lastX = x; downY = lastY = y; downAt = millis();
  } else if (down) {
    lastX = x; lastY = y;
  } else if (!down && fingerDown) {
    fingerDown = false;
    int dx = lastX - downX, dy = lastY - downY;
    if (abs(dx) > 60 || abs(dy) > 60) onSwipe(dx, dy);
    else if (millis() - downAt < 600) onTap(downX, downY);
  }
}

// ================= Setup / loop =================
void setup() {
  Serial.begin(115200);
  Wire.begin(IIC_SDA, IIC_SCL);

  // Power chip: keep all rails on (needed on battery / power bank), set PWR button
  pmuReady = PMU.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (pmuReady) {
    PMU.disableTSPinMeasure();
    PMU.setPowerKeyPressOffTime(XPOWERS_POWEROFF_4S);
    PMU.setPowerKeyPressOnTime(XPOWERS_POWERON_128MS);
    PMU.enableDC1(); PMU.enableDC2(); PMU.enableDC3();
    PMU.enableDC4(); PMU.enableDC5();
    PMU.enableALDO1(); PMU.enableALDO2(); PMU.enableALDO3(); PMU.enableALDO4();
    PMU.enableBLDO1(); PMU.enableBLDO2();
    PMU.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    PMU.clearIrqStatus();
    PMU.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ);
  }

  if (!panel->begin()) Serial.println("display begin failed");
  gfx = new Arduino_Canvas(W, H, panel);
  gfx->begin(GFX_SKIP_OUTPUT_BEGIN);
  panel->setBrightness(brightness);
  gfx->fillScreen(C_BLACK);
  char ver[16];
  snprintf(ver, sizeof(ver), "v%d", FW_VERSION);
  textCentered("HoloWatch", 190, 4, C_CYAN, 0);
  textCentered(ver, 250, 2, C_GRAY, 0);
  gfx->flush();

  artBuf = (uint16_t *)ps_malloc(ART * ART * 2);

  pinMode(TP_RESET, OUTPUT);
  digitalWrite(TP_RESET, LOW);  delay(30);
  digitalWrite(TP_RESET, HIGH); delay(50);
  touch.setPins(TP_RESET, TP_INT);
  touchOk = touch.begin(Wire, CST92XX_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (touchOk) {
    touch.setMaxCoordinates(LCD_WIDTH, LCD_HEIGHT);
    touch.setMirrorXY(true, true);   // match this panel's orientation
  } else {
    Serial.println("touch init failed");
  }

  startBLE();
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
  delay(800);
}

void loop() {
  if (updating) { renderUpdating(); delay(100); return; }

  // PWR button short press: screen on/off
  if (pmuReady) {
    PMU.getIrqStatus();
    if (PMU.isPekeyShortPressIrq()) {
      displayOn = !displayOn;
      panel->setBrightness(displayOn ? brightness : 0);
    }
    PMU.clearIrqStatus();
  }
  if (!displayOn) { if (amsSetupPending) setupAMS(); delay(50); return; }

  if (amsSetupPending) setupAMS();

  if (trackChanged) {
    trackChanged = false;
    char q[200];
    portENTER_CRITICAL(&stateMux);
    snprintf(q, sizeof(q), "%s %s", trackArtist, trackTitle);
    portEXIT_CRITICAL(&stateMux);
    if (strcmp(q, artQuery) != 0 && strlen(q) > 2) {
      strcpy(artQuery, q);
      artReady = false;
      artWanted = true;
    }
  }

  handleTouch();
  render();
  delay(10);
}
