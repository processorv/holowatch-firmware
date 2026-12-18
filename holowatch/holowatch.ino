// HoloWatch firmware - Waveshare ESP32-S3-Touch-AMOLED-1.75
// - 4-way glowing orb for a 4-sided Pepper's ghost pyramid
// - Wi-Fi setup hotspot "HoloWatch-Setup" on first boot (no passwords in code)
// - Updates itself from this repo's newest GitHub Release

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include "Arduino_GFX_Library.h"
#include "pin_config.h"
#include "XPowersLib.h"
#include "version.h"

// ---------- Update source ----------
#define REPO "processorv/holowatch-firmware"
const char *VERSION_URL  = "https://github.com/" REPO "/releases/latest/download/version.txt";
const char *FIRMWARE_URL = "https://github.com/" REPO "/releases/latest/download/firmware.bin";
const uint32_t CHECK_EVERY_MS = 60UL * 1000UL;   // look for updates every 60 seconds (auto, no restart needed)

// ---------- Display (same setup as Waveshare's HelloWorld) ----------
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *gfx = new Arduino_CO5300(
  bus, LCD_RESET, 0 /* rotation */, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);

// ---------- Hologram settings ----------
const int CX = 233, CY = 233;   // center of the 466 x 466 screen
int ORB_DIST = 110;             // pixels from center to each orb (bigger = farther out)
int ORB_R    = 40;              // orb radius in pixels
const int LAYERS = 9;           // glow layers

float prevMX[4], prevMY[4];
int   prevMR[4];
bool  firstFrame = true;

WiFiManager wm;
bool wifiReady = false;
char apPass[12];
uint32_t lastCheck = 0;
XPowersPMU PMU;
bool pmuReady = false;
bool displayOn = true;

// ---------- Small UI helpers ----------
void centerText(const char *s, int y, uint8_t size, uint16_t color) {
  int w = (int)strlen(s) * 6 * size;
  gfx->setTextSize(size);
  gfx->setTextColor(color);
  gfx->setCursor((LCD_WIDTH - w) / 2, y);
  gfx->print(s);
}

void drawUiRing() {
  // subtle decorative ring for the round display
  gfx->drawCircle(CX, CY, 228, gfx->color565(40, 0, 70));
  gfx->drawCircle(CX, CY, 227, gfx->color565(25, 0, 45));
  gfx->drawCircle(CX, CY, 180, gfx->color565(18, 0, 35));
}

void showStatus(const char *line1, const char *line2 = "", const char *line3 = "") {
  gfx->fillScreen(RGB565_BLACK);
  drawUiRing();
  // purple accent dots
  gfx->fillCircle(CX, 120, 5, gfx->color565(180, 80, 255));
  gfx->fillCircle(CX - 18, 128, 3, gfx->color565(90, 40, 180));
  gfx->fillCircle(CX + 18, 128, 3, gfx->color565(90, 40, 180));
  centerText("HOLOWATCH", 150, 2, gfx->color565(180, 120, 255));
  centerText(line1, 200, 3, gfx->color565(220, 170, 255));
  centerText(line2, 255, 2, RGB565_WHITE);
  centerText(line3, 285, 2, RGB565_WHITE);
  firstFrame = true;
}

void drawProgress(int cur, int total) {
  if (total <= 0) return;
  int w = 280, h = 16, x = (LCD_WIDTH - w) / 2, y = 330;
  gfx->drawRoundRect(x, y, w, h, 6, gfx->color565(120, 70, 180));
  int fill = (int)((long)(w - 6) * cur / total);
  if (fill < 0) fill = 0;
  if (fill > w - 6) fill = w - 6;
  gfx->fillRoundRect(x + 3, y + 3, fill, h - 6, 4, gfx->color565(180, 90, 255));
  // percent
  char pct[16];
  snprintf(pct, sizeof(pct), "%d%%", (int)((long)100 * cur / total));
  centerText(pct, 355, 2, gfx->color565(210, 180, 255));
}

// ---------- Self-update from GitHub Releases ----------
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

  Serial.printf("Running v%d, latest v%d\n", FW_VERSION, latest);
  if (latest <= FW_VERSION) return;

  char buf[32];
  snprintf(buf, sizeof(buf), "v%d -> v%d", FW_VERSION, latest);
  showStatus("Updating...", buf, "don't unplug");

  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(true);
  httpUpdate.onProgress(drawProgress);
  t_httpUpdate_return r = httpUpdate.update(client, FIRMWARE_URL);

  if (r == HTTP_UPDATE_FAILED) {
    showStatus("Update failed", httpUpdate.getLastErrorString().c_str());
    delay(3000);
    gfx->fillScreen(RGB565_BLACK);
    firstFrame = true;
  }
}

// ---------- Hologram ----------
uint16_t holoColor(float k, float bright) {   // k: 0 = outer edge, 1 = core
  float r, g, b;
  if (k < 0.5f) {             // deep purple -> bright purple
    float t = k / 0.5f;
    r = 40  * (1 - t) + 150 * t;
    g = 0   * (1 - t) + 40  * t;
    b = 90  * (1 - t) + 255 * t;
  } else {                    // bright purple -> pale violet core
    float t = (k - 0.5f) / 0.5f;
    r = 150 * (1 - t) + 230 * t;
    g = 40  * (1 - t) + 190 * t;
    b = 255;
  }
  float s = bright * (0.25f + 0.75f * k);
  return gfx->color565((uint8_t)fminf(255.0f, r * s),
                       (uint8_t)fminf(255.0f, g * s),
                       (uint8_t)fminf(255.0f, b * s));
}

void drawHologramFrame() {
  float t     = millis() / 1000.0f;
  float pulse = 0.75f + 0.25f * sinf(t * 2.0f);
  float a     = t * 1.6f;

  for (int i = 0; i < 4; i++) {
    float th = i * PI / 2.0f;
    float ux = cosf(th), uy = sinf(th);     // away from center
    float vx = -uy,      vy = ux;           // sideways
    float ox = CX + ux * ORB_DIST;
    float oy = CY + uy * ORB_DIST;

    if (!firstFrame) gfx->fillCircle(prevMX[i], prevMY[i], prevMR[i] + 1, RGB565_BLACK);

    for (int L = LAYERS; L >= 1; L--) {
      float k = 1.0f - (float)L / LAYERS;
      int   r = ORB_R * L / LAYERS;
      gfx->fillCircle(ox, oy, r, holoColor(k, pulse));
    }

    float mx = cosf(a) * ORB_R * 1.8f;
    float my = sinf(a) * ORB_R * 0.45f;
    int   mr = (sinf(a) > 0) ? 7 : 4;
    float px = ox + vx * mx + ux * my;
    float py = oy + vy * mx + uy * my;
    gfx->fillCircle(px, py, mr, gfx->color565(210, 140, 255));
    prevMX[i] = px; prevMY[i] = py; prevMR[i] = mr;
  }
  firstFrame = false;
}

// ---------- Setup / loop ----------
void setup() {
  Serial.begin(115200);
  Wire.begin(IIC_SDA, IIC_SCL);

  if (!gfx->begin()) Serial.println("gfx->begin() failed!");
  gfx->fillScreen(RGB565_BLACK);
  gfx->setBrightness(255);

  // Keep the board alive on battery/powerbank (AXP2101 PMU).
  // PWR key: short press = toggle screen on/off, long press (4s) = power off.
  pmuReady = PMU.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (pmuReady) {
    PMU.disableTSPinMeasure(); // TS not used as NTC on this board
    PMU.setPowerKeyPressOffTime(XPOWERS_POWEROFF_4S);
    PMU.setPowerKeyPressOnTime(XPOWERS_POWERON_128MS);
    // keep rails on while running on battery/powerbank
    PMU.enableDC1(); PMU.enableDC2(); PMU.enableDC3();
    PMU.enableDC4(); PMU.enableDC5();
    PMU.enableALDO1(); PMU.enableALDO2(); PMU.enableALDO3(); PMU.enableALDO4();
    PMU.enableBLDO1(); PMU.enableBLDO2();
    PMU.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    PMU.clearIrqStatus();
    PMU.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ);
  } else {
    Serial.println("AXP2101 not found (continuing without PMU config)");
  }

  char ver[16];
  snprintf(ver, sizeof(ver), "firmware v%d", FW_VERSION);
  showStatus("Booting", ver, "purple orb mode");
  delay(1200);

  // Setup-hotspot password: 8 digits unique to this watch, shown only on its screen
  uint64_t mac = ESP.getEfuseMac();
  snprintf(apPass, sizeof(apPass), "%08lu", (unsigned long)(10000000UL + (uint32_t)(mac % 90000000ULL)));

  WiFi.mode(WIFI_STA);
  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(0);
  if (wm.autoConnect("HoloWatch-Setup", apPass)) {
    wifiReady = true;
  } else {
    gfx->fillScreen(RGB565_BLACK);
    drawUiRing();
    gfx->fillCircle(CX, 120, 5, gfx->color565(180, 80, 255));
    gfx->fillCircle(CX - 18, 128, 3, gfx->color565(90, 40, 180));
    gfx->fillCircle(CX + 18, 128, 3, gfx->color565(90, 40, 180));
    centerText("HOLOWATCH", 150, 2, gfx->color565(180, 120, 255));
    centerText("Wi-Fi Setup", 200, 3, gfx->color565(220, 170, 255));
    centerText("Join network:", 250, 2, RGB565_WHITE);
    centerText("HoloWatch-Setup", 278, 2, gfx->color565(180, 220, 255));
    centerText("Password:", 316, 2, RGB565_WHITE);
    centerText(apPass, 344, 3, gfx->color565(255, 210, 120));
    centerText("Then pick your Wi-Fi", 392, 2, RGB565_DARKGREY);
    firstFrame = true;
  }

  if (wifiReady) {
    checkForUpdate();
    lastCheck = millis();
    gfx->fillScreen(RGB565_BLACK);
    firstFrame = true;
  }
  // Not connected: keep the setup instructions visible on screen.
  // (Wi-Fi portal runs in the background via wm.process() in loop.)
}

void loop() {
  // PWR button (AXP2101): short press = screen on/off, long press (4s) = hardware power off.
  if (pmuReady) {
    PMU.getIrqStatus();
    if (PMU.isPekeyShortPressIrq()) {
      displayOn = !displayOn;
      gfx->setBrightness(displayOn ? 255 : 0);
      if (displayOn) { gfx->fillScreen(RGB565_BLACK); firstFrame = true; }
      PMU.clearIrqStatus();
    } else {
      PMU.clearIrqStatus();
    }
  }

  if (!wifiReady) {
    wm.process();
    if (WiFi.status() == WL_CONNECTED) {
      wifiReady = true;
      showStatus("Wi-Fi connected", "Checking for updates...", "");
      delay(800);
      checkForUpdate();
      lastCheck = millis();
      gfx->fillScreen(RGB565_BLACK);
      firstFrame = true;
      displayOn = true;
      gfx->setBrightness(255);
    }
    delay(20);
    return;   // keep the setup instructions on screen until Wi-Fi is set
  }

  if (millis() - lastCheck > CHECK_EVERY_MS) {
    lastCheck = millis();
    checkForUpdate(); // auto-update (no restart needed to trigger the check)
  }

  if (displayOn) {
    drawHologramFrame();
  } else {
    delay(50); // screen off: idle but keep Wi-Fi alive for OTA checks
  }
  delay(16);
}
