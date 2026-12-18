// HoloWatch firmware - Waveshare ESP32-S3-Touch-AMOLED-1.75  (LVGL interface)
//
// Swipe left / right between:
//   Clock      - big time, date, battery, Bluetooth / Wi-Fi, now-playing pill
//   Music      - album art, song, artist, progress ring, play / skip / volume
//   Hologram   - glowing 4-way orbs for the pyramid (tap to switch point-up / point-down)
//   Settings   - brightness slider, status, version, forget Wi-Fi
//
// Song info comes from the iPhone over Bluetooth (Apple Media Service).
// Album art: iPhones don't send covers to accessories, so the watch looks the song up
// on the iTunes Search API over Wi-Fi and downloads the cover.
// Wi-Fi setup: hotspot "HoloWatch-Setup", password shown in Settings.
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
#include <esp_timer.h>
#include <NimBLEDevice.h>
#include <JPEGDEC.h>
#include <lvgl.h>
#include "Arduino_GFX_Library.h"
#include "TouchDrvCSTXXX.hpp"
#include "pin_config.h"   // defines XPOWERS_CHIP_AXP2101, so it must come before XPowersLib
#include "XPowersLib.h"
#include "version.h"

// ================= Settings =================
#define REPO "processorv/holowatch-firmware"
const char *VERSION_URL  = "https://github.com/" REPO "/releases/latest/download/version.txt";
const char *FIRMWARE_URL = "https://github.com/" REPO "/releases/latest/download/firmware.bin";
const uint32_t CHECK_EVERY_MS = 60UL * 1000UL;
const char *TIMEZONE = "CST6CDT,M3.2.0,M11.1.0";   // US Central

// ================= Display / touch / power =================
const int W = 466, H = 466;
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *panel = new Arduino_CO5300(
  bus, LCD_RESET, 0 /* rotation */, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);

TouchDrvCST92xx touch;
bool touchOk = false;
XPowersPMU PMU;
bool pmuReady = false;
bool displayOn = true;
int brightness = 220;

// ================= Shared state =================
portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;

char trackTitle[96]  = "";
char trackArtist[96] = "";
char trackAlbum[96]  = "";
float trackDuration = 0;
int   playState = 0;
float playRate = 0;
float playElapsed = 0;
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

const int ART = 170;
uint16_t *artBuf = nullptr;
volatile bool artReady = false;
volatile bool artWanted = false;
char artQuery[200] = "";

WiFiManager wm;
char apPass[12];
volatile bool wifiReady = false;
volatile bool updating = false;
volatile int updCur = 0, updTotal = 0;
char updText[32] = "";
char wifiNote[48] = "";

void safeCopy(char *dst, size_t n, const uint8_t *src, size_t len) {
  size_t j = 0;
  for (size_t i = 0; i < len && j < n - 1; i++) {
    uint8_t c = src[i];
    if (c >= 32 && c < 127) dst[j++] = c;
    else if (c >= 0xC0) dst[j++] = '?';
  }
  dst[j] = 0;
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
  art.replace("100x100bb", "170x170bb");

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
    jpeg.setPixelType(RGB565_BIG_ENDIAN);   // matches LV_COLOR_16_SWAP 1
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

// ================= LVGL display + touch drivers =================
static lv_disp_draw_buf_t drawBuf;
const int BUF_LINES = 50;

void lvRounder(lv_disp_drv_t *d, lv_area_t *a) {   // panel needs even-aligned windows
  if (a->x1 % 2) a->x1--;
  if (a->y1 % 2) a->y1--;
  if (!(a->x2 % 2)) a->x2++;
  if (!(a->y2 % 2)) a->y2++;
}

// Screen transfer runs on core 0 while LVGL draws the next chunk on core 1.
SemaphoreHandle_t busLock;
TaskHandle_t flushTaskH;
lv_disp_drv_t *flushDrv;
lv_area_t flushArea;
lv_color_t *flushBuf;

void lvFlush(lv_disp_drv_t *d, const lv_area_t *a, lv_color_t *c) {
  flushDrv = d; flushArea = *a; flushBuf = c;
  xTaskNotifyGive(flushTaskH);
}

void flushTask(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    uint32_t w = flushArea.x2 - flushArea.x1 + 1, h = flushArea.y2 - flushArea.y1 + 1;
    xSemaphoreTake(busLock, portMAX_DELAY);
    panel->draw16bitBeRGBBitmap(flushArea.x1, flushArea.y1, (uint16_t *)flushBuf, w, h);   // already byte-swapped, no copy
    xSemaphoreGive(busLock);
    lv_disp_flush_ready(flushDrv);
  }
}

void setBright(int b) {
  xSemaphoreTake(busLock, portMAX_DELAY);
  panel->setBrightness(b);
  xSemaphoreGive(busLock);
}

void lvTouch(lv_indev_drv_t *d, lv_indev_data_t *data) {
  int16_t x[1], y[1];
  if (touchOk && displayOn && touch.getPoint(x, y, 1)) {
    data->state = LV_INDEV_STATE_PR;
    data->point.x = x[0];
    data->point.y = y[0];
  } else {
    data->state = LV_INDEV_STATE_REL;
  }
}

void lvTick(void *) { lv_tick_inc(2); }

LV_FONT_DECLARE(font_clock);

// ================= Theme =================
#define COL_BG      lv_color_hex(0x000000)
#define COL_NAVY    lv_color_hex(0x04122E)
#define COL_BLUE    lv_color_hex(0x2B7FFF)
#define COL_ICE     lv_color_hex(0xA9D4FF)
#define COL_TEXT    lv_color_hex(0xFFFFFF)
#define COL_MUTED   lv_color_hex(0x7D8BA6)
#define COL_CARD    lv_color_hex(0x0E1830)
#define COL_OFF     lv_color_hex(0x2A3550)
#define COL_GREEN   lv_color_hex(0x3DDC84)

lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color, const char *txt) {
  lv_obj_t *l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, color, 0);
  lv_label_set_text(l, txt);
  return l;
}

void setText(lv_obj_t *l, const char *txt) {
  if (strcmp(lv_label_get_text(l), txt) != 0) lv_label_set_text(l, txt);
}

lv_obj_t *circle(lv_obj_t *parent, int d, lv_color_t col, lv_opa_t opa) {
  lv_obj_t *o = lv_obj_create(parent);
  lv_obj_remove_style_all(o);
  lv_obj_set_size(o, d, d);
  lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(o, col, 0);
  lv_obj_set_style_bg_opa(o, opa, 0);
  lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
  return o;
}

void tileBackground(lv_obj_t *t) {
  lv_obj_set_style_bg_opa(t, LV_OPA_TRANSP, 0);   // the tileview paints black once
}

// ================= UI objects =================
lv_obj_t *tv, *tiles[4];
lv_obj_t *dots[4];
int curTile = 0;

// clock
lv_obj_t *clkTime, *clkAmPm, *clkDate, *clkBt, *clkWifi, *clkBatt, *clkPill, *clkPillTxt;
// music
lv_obj_t *musArc, *musArtBox, *musArt, *musNote, *musTitle, *musArtist, *musPos, *musDur, *musPlayLbl, *musHint, *musToast;
lv_img_dsc_t artDsc;
bool artShown = false;
uint32_t toastUntil = 0;
// hologram
lv_obj_t *holoOrb[4], *holoMoon[4], *holoHint;
bool holoPointUp = false;
// settings
lv_obj_t *setBt, *setWifi, *setWifi2, *setBatt, *setVer, *setSlider;
// update overlay
lv_obj_t *updBox, *updLbl, *updBar;

// ================= Tile: Clock =================
void goMusic(lv_event_t *e) { lv_obj_set_tile_id(tv, 1, 0, LV_ANIM_ON); }

void buildClock(lv_obj_t *t) {
  tileBackground(t);

  // status row
  lv_obj_t *row = lv_obj_create(t);
  lv_obj_remove_style_all(row);
  lv_obj_set_size(row, 220, 30);
  lv_obj_align(row, LV_ALIGN_TOP_MID, 0, 52);
  lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(row, 18, 0);
  clkBt   = label(row, &lv_font_montserrat_20, COL_OFF, LV_SYMBOL_BLUETOOTH);
  clkWifi = label(row, &lv_font_montserrat_20, COL_OFF, LV_SYMBOL_WIFI);
  clkBatt = label(row, &lv_font_montserrat_18, COL_MUTED, LV_SYMBOL_BATTERY_FULL);

  // glow ring behind the time
  lv_obj_t *ring = lv_obj_create(t);
  lv_obj_remove_style_all(ring);
  lv_obj_set_size(ring, 330, 330);
  lv_obj_align(ring, LV_ALIGN_CENTER, 0, -6);
  lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_border_width(ring, 2, 0);
  lv_obj_set_style_border_color(ring, COL_BLUE, 0);
  lv_obj_set_style_border_opa(ring, LV_OPA_30, 0);
  lv_obj_clear_flag(ring, LV_OBJ_FLAG_CLICKABLE);

  clkTime = label(t, &font_clock, COL_TEXT, "--:--");
  lv_obj_set_width(clkTime, 400);
  lv_obj_set_style_text_align(clkTime, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(clkTime, LV_ALIGN_CENTER, 0, -34);

  clkAmPm = label(t, &lv_font_montserrat_22, COL_BLUE, "");
  lv_obj_align(clkAmPm, LV_ALIGN_CENTER, 0, 28);
  clkDate = label(t, &lv_font_montserrat_22, COL_MUTED, "");
  lv_obj_align(clkDate, LV_ALIGN_CENTER, 0, 62);

  // now-playing pill (tap -> music)
  clkPill = lv_obj_create(t);
  lv_obj_remove_style_all(clkPill);
  lv_obj_set_size(clkPill, 290, 50);
  lv_obj_align(clkPill, LV_ALIGN_BOTTOM_MID, 0, -78);
  lv_obj_set_style_radius(clkPill, 25, 0);
  lv_obj_set_style_bg_color(clkPill, COL_CARD, 0);
  lv_obj_set_style_bg_opa(clkPill, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(clkPill, COL_BLUE, 0);
  lv_obj_set_style_border_width(clkPill, 1, 0);
  lv_obj_set_style_border_opa(clkPill, LV_OPA_40, 0);
  lv_obj_add_event_cb(clkPill, goMusic, LV_EVENT_CLICKED, NULL);
  clkPillTxt = label(clkPill, &lv_font_montserrat_18, COL_TEXT, "");
  lv_label_set_long_mode(clkPillTxt, LV_LABEL_LONG_SCROLL_CIRCULAR);
  lv_obj_set_width(clkPillTxt, 250);
  lv_obj_set_style_text_align(clkPillTxt, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_center(clkPillTxt);
  lv_obj_add_flag(clkPill, LV_OBJ_FLAG_HIDDEN);
}

// ================= Tile: Music =================
enum { AMS_PLAY_ = 0, AMS_PAUSE_ = 1, AMS_TOGGLE_ = 2, AMS_NEXT_ = 3, AMS_PREV_ = 4, AMS_VUP_ = 5, AMS_VDOWN_ = 6 };
void amsCommand(uint8_t cmd);

void showToast(const char *s) {
  lv_label_set_text(musToast, s);
  lv_obj_clear_flag(musToast, LV_OBJ_FLAG_HIDDEN);
  toastUntil = millis() + 1100;
}

void onPrev(lv_event_t *e)   { amsCommand(AMS_PREV_);   showToast(LV_SYMBOL_PREV "  Previous"); }
void onNext(lv_event_t *e)   { amsCommand(AMS_NEXT_);   showToast("Next  " LV_SYMBOL_NEXT); }
void onToggle(lv_event_t *e) { amsCommand(AMS_TOGGLE_); }
void onVolDn(lv_event_t *e)  { amsCommand(AMS_VDOWN_);  showToast(LV_SYMBOL_VOLUME_MID "  -"); }
void onVolUp(lv_event_t *e)  { amsCommand(AMS_VUP_);    showToast(LV_SYMBOL_VOLUME_MAX "  +"); }

lv_obj_t *iconBtn(lv_obj_t *parent, const char *sym, int size, bool filled, lv_event_cb_t cb, lv_obj_t **lblOut = nullptr) {
  lv_obj_t *b = lv_btn_create(parent);
  lv_obj_remove_style_all(b);
  lv_obj_set_size(b, size, size);
  lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(b, filled ? COL_BLUE : COL_CARD, 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(b, COL_ICE, LV_STATE_PRESSED);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *l = label(b, filled ? &lv_font_montserrat_28 : &lv_font_montserrat_22, COL_TEXT, sym);
  lv_obj_center(l);
  if (lblOut) *lblOut = l;
  return b;
}

void buildMusic(lv_obj_t *t) {
  tileBackground(t);

  musArc = lv_arc_create(t);
  lv_obj_set_size(musArc, 452, 452);
  lv_obj_center(musArc);
  lv_arc_set_rotation(musArc, 270);
  lv_arc_set_bg_angles(musArc, 0, 360);
  lv_arc_set_range(musArc, 0, 1000);
  lv_arc_set_value(musArc, 0);
  lv_obj_remove_style(musArc, NULL, LV_PART_KNOB);
  lv_obj_clear_flag(musArc, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_arc_width(musArc, 6, LV_PART_MAIN);
  lv_obj_set_style_arc_width(musArc, 6, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(musArc, COL_CARD, LV_PART_MAIN);
  lv_obj_set_style_arc_color(musArc, COL_BLUE, LV_PART_INDICATOR);

  // album art (rounded)
  musArtBox = lv_obj_create(t);
  lv_obj_remove_style_all(musArtBox);
  lv_obj_set_size(musArtBox, 170, 170);
  lv_obj_align(musArtBox, LV_ALIGN_TOP_MID, 0, 46);
  lv_obj_set_style_radius(musArtBox, 26, 0);
  lv_obj_set_style_clip_corner(musArtBox, true, 0);
  lv_obj_set_style_bg_color(musArtBox, COL_CARD, 0);
  lv_obj_set_style_bg_opa(musArtBox, LV_OPA_COVER, 0);
  lv_obj_clear_flag(musArtBox, LV_OBJ_FLAG_CLICKABLE);
  musNote = label(musArtBox, &lv_font_montserrat_48, COL_BLUE, LV_SYMBOL_AUDIO);
  lv_obj_center(musNote);
  musArt = lv_img_create(musArtBox);
  lv_obj_set_size(musArt, ART, ART);
  lv_obj_center(musArt);
  lv_obj_add_flag(musArt, LV_OBJ_FLAG_HIDDEN);

  musTitle = label(t, &lv_font_montserrat_24, COL_TEXT, "Nothing playing");
  lv_label_set_long_mode(musTitle, LV_LABEL_LONG_SCROLL_CIRCULAR);
  lv_obj_set_width(musTitle, 330);
  lv_obj_set_style_text_align(musTitle, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(musTitle, LV_ALIGN_TOP_MID, 0, 228);

  musArtist = label(t, &lv_font_montserrat_18, COL_MUTED, "");
  lv_label_set_long_mode(musArtist, LV_LABEL_LONG_SCROLL_CIRCULAR);
  lv_obj_set_width(musArtist, 300);
  lv_obj_set_style_text_align(musArtist, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(musArtist, LV_ALIGN_TOP_MID, 0, 262);

  musPos = label(t, &lv_font_montserrat_14, COL_MUTED, "0:00");
  lv_obj_align(musPos, LV_ALIGN_TOP_MID, -70, 290);
  musDur = label(t, &lv_font_montserrat_14, COL_MUTED, "0:00");
  lv_obj_align(musDur, LV_ALIGN_TOP_MID, 70, 290);

  // controls
  lv_obj_t *row = lv_obj_create(t);
  lv_obj_remove_style_all(row);
  lv_obj_set_size(row, 300, 84);
  lv_obj_align(row, LV_ALIGN_TOP_MID, 0, 314);
  lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  iconBtn(row, LV_SYMBOL_PREV, 58, false, onPrev);
  iconBtn(row, LV_SYMBOL_PLAY, 80, true, onToggle, &musPlayLbl);
  iconBtn(row, LV_SYMBOL_NEXT, 58, false, onNext);

  lv_obj_t *vrow = lv_obj_create(t);
  lv_obj_remove_style_all(vrow);
  lv_obj_set_size(vrow, 170, 46);
  lv_obj_align(vrow, LV_ALIGN_TOP_MID, 0, 398);
  lv_obj_set_flex_flow(vrow, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(vrow, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  iconBtn(vrow, LV_SYMBOL_MINUS, 40, false, onVolDn);
  label(vrow, &lv_font_montserrat_18, COL_MUTED, LV_SYMBOL_VOLUME_MID);
  iconBtn(vrow, LV_SYMBOL_PLUS, 40, false, onVolUp);

  musHint = label(t, &lv_font_montserrat_16, COL_ICE, "");
  lv_obj_set_width(musHint, 300);
  lv_obj_set_style_text_align(musHint, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(musHint, LV_ALIGN_TOP_MID, 0, 120);
  lv_obj_add_flag(musHint, LV_OBJ_FLAG_HIDDEN);

  musToast = label(t, &lv_font_montserrat_18, COL_TEXT, "");
  lv_obj_set_style_bg_color(musToast, COL_BLUE, 0);
  lv_obj_set_style_bg_opa(musToast, LV_OPA_80, 0);
  lv_obj_set_style_radius(musToast, 14, 0);
  lv_obj_set_style_pad_hor(musToast, 14, 0);
  lv_obj_set_style_pad_ver(musToast, 6, 0);
  lv_obj_align(musToast, LV_ALIGN_TOP_MID, 0, 16);
  lv_obj_add_flag(musToast, LV_OBJ_FLAG_HIDDEN);
}

// ================= Tile: Hologram =================
// Each orb is one pre-rendered, fully opaque image (glow baked in on black),
// so drawing it is a plain copy - no transparency blending every frame.
const int ORB = 110;
lv_color_t *orbPix = nullptr;
lv_img_dsc_t orbDsc;

void renderOrb() {
  orbPix = (lv_color_t *)ps_malloc(ORB * ORB * sizeof(lv_color_t));
  if (!orbPix) return;
  const float c = (ORB - 1) / 2.0f;
  for (int y = 0; y < ORB; y++) {
    for (int x = 0; x < ORB; x++) {
      float d = sqrtf((x - c) * (x - c) + (y - c) * (y - c)) / c;   // 0 center .. 1 edge
      float r, g, b;
      if (d < 0.42f) {                       // solid sphere with soft highlight
        float k = d / 0.42f;
        float hl = expf(-((x - c + 12) * (x - c + 12) + (y - c + 12) * (y - c + 12)) / 180.0f);
        r = 40 + 30 * (1 - k) + 200 * hl;
        g = 120 + 70 * (1 - k) + 130 * hl;
        b = 255;
        float rim = k > 0.85f ? (k - 0.85f) / 0.15f : 0;   // brighter rim
        r += 60 * rim; g += 60 * rim;
      } else {                                // glow falloff
        float k = (d - 0.42f) / 0.58f;
        float gl = powf(fmaxf(0, 1 - k), 2.4f);
        r = 20 * gl; g = 90 * gl; b = 255 * gl;
      }
      r = fminf(255, r); g = fminf(255, g); b = fminf(255, b);
      orbPix[y * ORB + x] = lv_color_make((uint8_t)r, (uint8_t)g, (uint8_t)b);
    }
  }
  memset(&orbDsc, 0, sizeof(orbDsc));
  orbDsc.header.w = ORB;
  orbDsc.header.h = ORB;
  orbDsc.header.cf = LV_IMG_CF_TRUE_COLOR;
  orbDsc.data_size = ORB * ORB * sizeof(lv_color_t);
  orbDsc.data = (const uint8_t *)orbPix;
}

void layoutHolo() {
  int dist = holoPointUp ? 160 : 108;
  for (int i = 0; i < 4; i++) {
    float th = i * PI / 2.0f;
    lv_obj_align(holoOrb[i], LV_ALIGN_CENTER, (int)(cosf(th) * dist), (int)(sinf(th) * dist));
  }
}

void onHoloTap(lv_event_t *e) {
  holoPointUp = !holoPointUp;
  layoutHolo();
  lv_label_set_text(holoHint, holoPointUp ? "Point-up layout" : "Point-down layout");
}

void buildHolo(lv_obj_t *t) {
  lv_obj_set_style_bg_opa(t, LV_OPA_TRANSP, 0);
  lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(t, onHoloTap, LV_EVENT_SHORT_CLICKED, NULL);
  renderOrb();
  for (int i = 0; i < 4; i++) {
    holoOrb[i] = lv_img_create(t);
    if (orbPix) lv_img_set_src(holoOrb[i], &orbDsc);
    lv_obj_clear_flag(holoOrb[i], LV_OBJ_FLAG_CLICKABLE);
    holoMoon[i] = circle(t, 12, lv_color_hex(0xBFE0FF), LV_OPA_COVER);
  }
  layoutHolo();
  holoHint = label(t, &lv_font_montserrat_16, COL_MUTED, "Tap to switch layout");
  lv_obj_align(holoHint, LV_ALIGN_BOTTOM_MID, 0, -40);
}

// Only the small moons move, so each frame redraws a few tiny squares.
void animateHolo() {
  float a = millis() / 1000.0f * 1.6f;
  int dist = holoPointUp ? 160 : 108;
  for (int i = 0; i < 4; i++) {
    float th = i * PI / 2.0f;
    float ux = cosf(th), uy = sinf(th), vx = -uy, vy = ux;
    float mx = cosf(a) * 62;
    float my = sinf(a) * 16 * (holoPointUp ? -1 : 1);
    int px = (int)(ux * dist + vx * mx + ux * my), py = (int)(uy * dist + vy * mx + uy * my);
    lv_obj_align(holoMoon[i], LV_ALIGN_CENTER, px, py);
  }
}

// ================= Tile: Settings =================
void onBright(lv_event_t *e) {
  brightness = lv_slider_get_value(setSlider);
  if (displayOn) setBright(brightness);
}

void onForgetWifi(lv_event_t *e) {
  wm.resetSettings();
  delay(200);
  ESP.restart();
}

lv_obj_t *settingRow(lv_obj_t *parent, const char *icon, lv_obj_t **valueOut) {
  lv_obj_t *r = lv_obj_create(parent);
  lv_obj_remove_style_all(r);
  lv_obj_set_size(r, 320, 34);
  lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(r, 12, 0);
  label(r, &lv_font_montserrat_20, COL_BLUE, icon);
  *valueOut = label(r, &lv_font_montserrat_18, COL_TEXT, "");
  lv_label_set_long_mode(*valueOut, LV_LABEL_LONG_DOT);
  lv_obj_set_width(*valueOut, 280);
  return r;
}

void buildSettings(lv_obj_t *t) {
  tileBackground(t);
  lv_obj_t *title = label(t, &lv_font_montserrat_28, COL_TEXT, "Settings");
  lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 48);

  lv_obj_t *col = lv_obj_create(t);
  lv_obj_remove_style_all(col);
  lv_obj_set_size(col, 320, 200);
  lv_obj_align(col, LV_ALIGN_TOP_MID, 10, 96);
  lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(col, 2, 0);
  settingRow(col, LV_SYMBOL_BLUETOOTH, &setBt);
  settingRow(col, LV_SYMBOL_WIFI, &setWifi);
  lv_obj_t *r2 = settingRow(col, " ", &setWifi2);
  lv_obj_set_style_text_color(setWifi2, COL_MUTED, 0);
  (void)r2;
  settingRow(col, LV_SYMBOL_BATTERY_FULL, &setBatt);
  settingRow(col, LV_SYMBOL_REFRESH, &setVer);

  lv_obj_t *bl = label(t, &lv_font_montserrat_16, COL_MUTED, LV_SYMBOL_EYE_OPEN "  Brightness");
  lv_obj_align(bl, LV_ALIGN_TOP_MID, 0, 300);
  setSlider = lv_slider_create(t);
  lv_obj_set_width(setSlider, 260);
  lv_obj_align(setSlider, LV_ALIGN_TOP_MID, 0, 332);
  lv_slider_set_range(setSlider, 20, 255);
  lv_slider_set_value(setSlider, brightness, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(setSlider, COL_CARD, LV_PART_MAIN);
  lv_obj_set_style_bg_color(setSlider, COL_BLUE, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(setSlider, COL_ICE, LV_PART_KNOB);
  lv_obj_add_event_cb(setSlider, onBright, LV_EVENT_VALUE_CHANGED, NULL);

  lv_obj_t *fb = lv_btn_create(t);
  lv_obj_set_size(fb, 170, 40);
  lv_obj_align(fb, LV_ALIGN_TOP_MID, 0, 372);
  lv_obj_set_style_radius(fb, 20, 0);
  lv_obj_set_style_bg_color(fb, COL_CARD, 0);
  lv_obj_set_style_shadow_width(fb, 0, 0);
  lv_obj_add_event_cb(fb, onForgetWifi, LV_EVENT_LONG_PRESSED, NULL);
  lv_obj_t *fl = label(fb, &lv_font_montserrat_14, COL_MUTED, "Hold: forget Wi-Fi");
  lv_obj_center(fl);
}

// ================= Navigation dots + update overlay =================
void onTileChanged(lv_event_t *e) {
  lv_obj_t *act = lv_tileview_get_tile_act(tv);
  for (int i = 0; i < 4; i++) {
    if (tiles[i] == act) curTile = i;
  }
  for (int i = 0; i < 4; i++) {
    lv_obj_set_size(dots[i], i == curTile ? 20 : 8, 8);
    lv_obj_set_style_bg_color(dots[i], i == curTile ? COL_ICE : COL_OFF, 0);
  }
}

void buildUI() {
  lv_obj_t *scr = lv_scr_act();
  lv_obj_set_style_bg_color(scr, COL_BG, 0);

  tv = lv_tileview_create(scr);
  lv_obj_set_style_bg_color(tv, COL_BG, 0);
  lv_obj_set_style_bg_opa(tv, LV_OPA_COVER, 0);
  lv_obj_set_scrollbar_mode(tv, LV_SCROLLBAR_MODE_OFF);
  tiles[0] = lv_tileview_add_tile(tv, 0, 0, LV_DIR_RIGHT);
  tiles[1] = lv_tileview_add_tile(tv, 1, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
  tiles[2] = lv_tileview_add_tile(tv, 2, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
  tiles[3] = lv_tileview_add_tile(tv, 3, 0, LV_DIR_LEFT);
  for (int i = 0; i < 4; i++) lv_obj_set_scrollbar_mode(tiles[i], LV_SCROLLBAR_MODE_OFF);
  buildClock(tiles[0]);
  buildMusic(tiles[1]);
  buildHolo(tiles[2]);
  buildSettings(tiles[3]);
  lv_obj_add_event_cb(tv, onTileChanged, LV_EVENT_VALUE_CHANGED, NULL);

  lv_obj_t *dotRow = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(dotRow);
  lv_obj_set_size(dotRow, 90, 12);
  lv_obj_align(dotRow, LV_ALIGN_BOTTOM_MID, 0, -14);
  lv_obj_set_flex_flow(dotRow, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(dotRow, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(dotRow, 6, 0);
  lv_obj_clear_flag(dotRow, LV_OBJ_FLAG_CLICKABLE);
  for (int i = 0; i < 4; i++) {
    dots[i] = lv_obj_create(dotRow);
    lv_obj_remove_style_all(dots[i]);
    lv_obj_set_style_radius(dots[i], 4, 0);
    lv_obj_set_style_bg_opa(dots[i], LV_OPA_COVER, 0);
    lv_obj_clear_flag(dots[i], LV_OBJ_FLAG_CLICKABLE);
  }
  onTileChanged(NULL);

  updBox = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(updBox);
  lv_obj_set_size(updBox, W, H);
  lv_obj_set_style_bg_color(updBox, COL_BG, 0);
  lv_obj_set_style_bg_opa(updBox, LV_OPA_COVER, 0);
  lv_obj_t *ut = label(updBox, &lv_font_montserrat_28, COL_ICE, LV_SYMBOL_DOWNLOAD "  Updating");
  lv_obj_align(ut, LV_ALIGN_CENTER, 0, -50);
  updLbl = label(updBox, &lv_font_montserrat_20, COL_MUTED, "");
  lv_obj_align(updLbl, LV_ALIGN_CENTER, 0, -6);
  updBar = lv_bar_create(updBox);
  lv_obj_set_size(updBar, 280, 10);
  lv_obj_align(updBar, LV_ALIGN_CENTER, 0, 36);
  lv_obj_set_style_bg_color(updBar, COL_CARD, LV_PART_MAIN);
  lv_obj_set_style_bg_color(updBar, COL_BLUE, LV_PART_INDICATOR);
  lv_bar_set_range(updBar, 0, 1000);
  lv_obj_t *un = label(updBox, &lv_font_montserrat_16, COL_MUTED, "Don't unplug");
  lv_obj_align(un, LV_ALIGN_CENTER, 0, 70);
  lv_obj_add_flag(updBox, LV_OBJ_FLAG_HIDDEN);
}

// ================= Refresh from shared state =================
void refreshUI(lv_timer_t *) {
  char buf[96];

  if (updating) {
    lv_obj_clear_flag(updBox, LV_OBJ_FLAG_HIDDEN);
    setText(updLbl, updText);
    if (updTotal > 0) lv_bar_set_value(updBar, (int)(1000LL * updCur / updTotal), LV_ANIM_OFF);
    return;
  }

  // battery
  static bool hasBatt = false, chg = false;
  static int pct = -1;
  static uint32_t lastBatt = 0;
  if (lastBatt == 0 || millis() - lastBatt > 5000) {   // battery reads are slow I2C; 5s is plenty
    lastBatt = millis() | 1;
    hasBatt = pmuReady && PMU.isBatteryConnect();
    pct = hasBatt ? PMU.getBatteryPercent() : -1;
    chg = hasBatt && PMU.isCharging();
  }
  const char *bsym = !hasBatt ? LV_SYMBOL_USB : chg ? LV_SYMBOL_CHARGE : pct > 75 ? LV_SYMBOL_BATTERY_FULL : pct > 50 ? LV_SYMBOL_BATTERY_3
                   : pct > 25 ? LV_SYMBOL_BATTERY_2 : pct > 8 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
  if (pct >= 0) snprintf(buf, sizeof(buf), "%s %d%%", bsym, pct); else snprintf(buf, sizeof(buf), "%s", bsym);
  setText(clkBatt, buf);

  // clock
  struct tm t;
  if (getLocalTime(&t, 0)) {
    int h = t.tm_hour % 12; if (h == 0) h = 12;
    snprintf(buf, sizeof(buf), "%d:%02d", h, t.tm_min);
    setText(clkTime, buf);
    setText(clkAmPm, t.tm_hour < 12 ? "AM" : "PM");
    strftime(buf, sizeof(buf), "%A, %b %d", &t);
    setText(clkDate, buf);
  } else {
    setText(clkTime, "--:--");
    setText(clkDate, wifiReady ? "Syncing time..." : "Connect Wi-Fi for time");
  }
  lv_obj_set_style_text_color(clkBt, amsReady ? COL_BLUE : bleConnected ? COL_ICE : COL_OFF, 0);
  lv_obj_set_style_text_color(clkWifi, wifiReady ? COL_GREEN : COL_OFF, 0);

  char title[96], artist[96];
  float dur; int st;
  portENTER_CRITICAL(&stateMux);
  strcpy(title, trackTitle); strcpy(artist, trackArtist); dur = trackDuration; st = playState;
  portEXIT_CRITICAL(&stateMux);

  if (title[0]) {
    snprintf(buf, sizeof(buf), "%s  %s", st ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE, title);
    setText(clkPillTxt, buf);
    lv_obj_clear_flag(clkPill, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(clkPill, LV_OBJ_FLAG_HIDDEN);
  }

  // music
  if (!bleConnected) {
    setText(musHint, "Pair on iPhone:\nSettings > Bluetooth > HoloWatch");
    lv_obj_clear_flag(musHint, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(musArtBox, LV_OBJ_FLAG_HIDDEN);
  } else if (!amsReady) {
    setText(musHint, "Linking to your music...");
    lv_obj_clear_flag(musHint, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(musArtBox, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(musHint, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(musArtBox, LV_OBJ_FLAG_HIDDEN);
  }
  setText(musTitle, title[0] ? title : "Nothing playing");
  setText(musArtist, artist);
  setText(musPlayLbl, st ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
  float el = currentElapsed();
  lv_arc_set_value(musArc, dur > 0 ? (int)(1000 * el / dur) : 0);
  fmtTime(el, buf); setText(musPos, buf);
  fmtTime(dur, buf); setText(musDur, buf);

  if (artReady && !artShown) {
    lv_img_cache_invalidate_src(&artDsc);
    lv_img_set_src(musArt, &artDsc);
    lv_obj_invalidate(musArt);
    lv_obj_clear_flag(musArt, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(musNote, LV_OBJ_FLAG_HIDDEN);
    artShown = true;
  } else if (!artReady && artShown) {
    lv_obj_add_flag(musArt, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(musNote, LV_OBJ_FLAG_HIDDEN);
    artShown = false;
  }
  if (toastUntil && millis() > toastUntil) { lv_obj_add_flag(musToast, LV_OBJ_FLAG_HIDDEN); toastUntil = 0; }

  // settings
  setText(setBt, amsReady ? "iPhone music linked" : bleConnected ? "Connected" : "Waiting to pair");
  if (wifiReady) {
    snprintf(buf, sizeof(buf), "%s", WiFi.SSID().c_str());
    setText(setWifi, buf);
    setText(setWifi2, "");
  } else {
    setText(setWifi, "Join HoloWatch-Setup");
    snprintf(buf, sizeof(buf), "Password: %s", apPass);
    setText(setWifi2, buf);
  }
  if (pct >= 0) snprintf(buf, sizeof(buf), "%d%%%s", pct, chg ? "  charging" : ""); else snprintf(buf, sizeof(buf), "USB power");
  setText(setBatt, buf);
  snprintf(buf, sizeof(buf), "Firmware v%d", FW_VERSION);
  setText(setVer, buf);
}

void holoTimer(lv_timer_t *) {
  if (curTile == 2 && displayOn && !updating) animateHolo();
}

// ================= Setup / loop =================
void setup() {
  Serial.begin(115200);
  Wire.begin(IIC_SDA, IIC_SCL);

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
    PMU.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    PMU.clearIrqStatus();
    PMU.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ);
  }

  if (!panel->begin()) Serial.println("display begin failed");
  panel->fillScreen(0x0000);
  panel->setBrightness(brightness);

  pinMode(TP_RESET, OUTPUT);
  digitalWrite(TP_RESET, LOW);  delay(30);
  digitalWrite(TP_RESET, HIGH); delay(50);
  touch.setPins(TP_RESET, TP_INT);
  touchOk = touch.begin(Wire, CST92XX_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (touchOk) {
    touch.setMaxCoordinates(LCD_WIDTH, LCD_HEIGHT);
    touch.setMirrorXY(true, true);
  }

  artBuf = (uint16_t *)ps_malloc(ART * ART * 2);
  if (artBuf) memset(artBuf, 0, ART * ART * 2);
  memset(&artDsc, 0, sizeof(artDsc));
  artDsc.header.always_zero = 0;
  artDsc.header.w = ART;
  artDsc.header.h = ART;
  artDsc.header.cf = LV_IMG_CF_TRUE_COLOR;
  artDsc.data_size = ART * ART * 2;
  artDsc.data = (const uint8_t *)artBuf;

  Wire.setClock(400000);   // faster touch + battery reads

  busLock = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(flushTask, "flush", 4096, nullptr, 5, &flushTaskH, 0);

  // LVGL
  lv_init();
  lv_color_t *b1 = (lv_color_t *)heap_caps_malloc(W * BUF_LINES * sizeof(lv_color_t), MALLOC_CAP_DMA);
  lv_color_t *b2 = (lv_color_t *)heap_caps_malloc(W * BUF_LINES * sizeof(lv_color_t), MALLOC_CAP_DMA);
  lv_disp_draw_buf_init(&drawBuf, b1, b2, W * BUF_LINES);
  static lv_disp_drv_t dd;
  lv_disp_drv_init(&dd);
  dd.hor_res = W;
  dd.ver_res = H;
  dd.flush_cb = lvFlush;
  dd.rounder_cb = lvRounder;
  dd.draw_buf = &drawBuf;
  lv_disp_drv_register(&dd);
  static lv_indev_drv_t id;
  lv_indev_drv_init(&id);
  id.type = LV_INDEV_TYPE_POINTER;
  id.read_cb = lvTouch;
  lv_indev_drv_register(&id);

  const esp_timer_create_args_t ta = { .callback = &lvTick, .name = "lv_tick" };
  esp_timer_handle_t th;
  esp_timer_create(&ta, &th);
  esp_timer_start_periodic(th, 2000);

  buildUI();
  lv_timer_create(refreshUI, 250, NULL);
  lv_timer_create(holoTimer, 30, NULL);
  refreshUI(NULL);

  startBLE();
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
}

void loop() {
  static uint32_t lastPmu = 0;
  if (pmuReady && millis() - lastPmu > 100) {
    lastPmu = millis();
    PMU.getIrqStatus();
    if (PMU.isPekeyShortPressIrq()) {
      displayOn = !displayOn;
      setBright(displayOn ? brightness : 0);
    }
    PMU.clearIrqStatus();
  }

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

  uint32_t wait = lv_timer_handler();
  delay(wait > 5 ? 5 : (wait < 1 ? 1 : wait));
}
