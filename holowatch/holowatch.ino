// HoloWatch firmware - Waveshare ESP32-S3-Touch-AMOLED-1.75
// - BLE media controller for iPhone (ESP32-S3 BLE HID): play/pause/next/prev/volume
// - Touchscreen buttons + IMU wrist-flick gestures
// - Wi-Fi OTA updates from GitHub Releases (background, non-blocking)
// - PWR button: short press = screen on/off, long press (4s) = power off

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <math.h>
#include <time.h>

#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLEServer.h>
#include <BLE2902.h>
#include <BLEHIDDevice.h>
#include <HIDTypes.h>

#include "Arduino_GFX_Library.h"
#include "pin_config.h"
#include "XPowersLib.h"
#include "SensorQMI8658.hpp"
#include "TouchDrvCSTXXX.hpp"
#include "version.h"

// ---------- Update source ----------
#define REPO "processorv/holowatch-firmware"
const char *VERSION_URL  = "https://github.com/" REPO "/releases/latest/download/version.txt";
const char *FIRMWARE_URL = "https://github.com/" REPO "/releases/latest/download/firmware.bin";
const uint32_t CHECK_EVERY_MS = 60UL * 1000UL; // auto-check every 60s

// ---------- Display ----------
Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *gfx = new Arduino_CO5300(
  bus, LCD_RESET, 0 /* rotation */, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);

// ---------- Peripherals ----------
XPowersPMU PMU;
bool pmuReady = false;
bool displayOn = true;

SensorQMI8658 qmi;
bool imuReady = false;

TouchDrvCST92xx touch;
bool touchReady = false;
volatile bool touchPending = false;

// ---------- Wi-Fi / OTA ----------
WiFiManager wm;
bool wifiReady = false;
char apPass[12];
uint32_t lastCheck = 0;
String otaStatus = "WiFi: starting";

// ---------- BLE HID (media consumer control) ----------
BLEHIDDevice *hid = nullptr;
BLECharacteristic *inputMedia = nullptr;
bool bleConnected = false;
bool bleAdvertising = false;

static const uint8_t REPORT_ID_MEDIA = 1;
static const uint8_t reportMap[] = {
  0x05, 0x0C,       // Usage Page (Consumer)
  0x09, 0x01,       // Usage (Consumer Control)
  0xA1, 0x01,       // Collection (Application)
  0x85, REPORT_ID_MEDIA, // Report ID (1)
  0x15, 0x00,       // Logical Minimum (0)
  0x25, 0x01,       // Logical Maximum (1)
  0x09, 0xCD,       // Usage (Play/Pause)
  0x09, 0xB5,       // Usage (Scan Next Track)
  0x09, 0xB6,       // Usage (Scan Previous Track)
  0x09, 0xEA,       // Usage (Volume Down)
  0x09, 0xE9,       // Usage (Volume Up)
  0x09, 0xE2,       // Usage (Mute)
  0x75, 0x01,       // Report Size (1)
  0x95, 0x06,       // Report Count (6)
  0x81, 0x02,       // Input (Data,Var,Abs)
  0x75, 0x01,       // Report Size (1)
  0x95, 0x02,       // Report Count (2) padding
  0x81, 0x03,       // Input (Const,Var,Abs)
  0xC0              // End Collection
};

enum MediaKey : uint8_t {
  MEDIA_PLAY_PAUSE = 0x01,
  MEDIA_NEXT       = 0x02,
  MEDIA_PREV       = 0x04,
  MEDIA_VOL_DOWN   = 0x08,
  MEDIA_VOL_UP     = 0x10,
  MEDIA_MUTE       = 0x20
};

class BleCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* pServer) override {
    bleConnected = true;
    bleAdvertising = false;
  }
  void onDisconnect(BLEServer* pServer) override {
    bleConnected = false;
    BLEDevice::startAdvertising();
    bleAdvertising = true;
  }
};

class OutputCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* characteristic) override {}
};

// ---------- UI ----------
static const int CX = 233;
static const int CY = 233;
static const int SW = 466;
static const int SH = 466;

struct Btn {
  int16_t x, y, w, h;
  const char *label;
  uint16_t color;
  uint8_t key;
};
Btn buttons[5] = {
  {  28, 260, 120, 90, "PREV", 0x2945, MEDIA_PREV },      // dark gray
  { 173, 260, 120, 90, "PLAY", 0x03EF, MEDIA_PLAY_PAUSE }, // teal-ish
  { 318, 260, 120, 90, "NEXT", 0x2945, MEDIA_NEXT },
  {  63, 370, 150, 70, "VOL -", 0x2104, MEDIA_VOL_DOWN },
  { 253, 370, 150, 70, "VOL +", 0x2104, MEDIA_VOL_UP },
};

String lastAction = "Ready";
uint32_t lastActionMs = 0;
uint32_t lastUiMs = 0;
int lastBleDrawn = -1;
int lastWifiDrawn = -1;

void IRAM_ATTR onTouchInterrupt() { touchPending = true; }
bool takeTouchInterrupt() {
  noInterrupts();
  bool p = touchPending;
  touchPending = false;
  interrupts();
  return p;
}

void centerText(const char *s, int y, uint8_t size, uint16_t color) {
  int w = (int)strlen(s) * 6 * size;
  gfx->setTextSize(size);
  gfx->setTextColor(color);
  gfx->setCursor((SW - w) / 2, y);
  gfx->print(s);
}

void drawRoundButton(const Btn &b, bool pressed) {
  uint16_t fill = pressed ? gfx->color565(255, 255, 255) : b.color;
  uint16_t border = gfx->color565(120, 200, 255);
  gfx->fillRoundRect(b.x, b.y, b.w, b.h, 18, fill);
  gfx->drawRoundRect(b.x, b.y, b.w, b.h, 18, border);
  uint8_t size = 2;
  int tw = (int)strlen(b.label) * 6 * size;
  gfx->setTextSize(size);
  gfx->setTextColor(pressed ? RGB565_BLACK : RGB565_WHITE);
  gfx->setCursor(b.x + (b.w - tw) / 2, b.y + (b.h - 8 * size) / 2);
  gfx->print(b.label);
}

void drawStatusBar() {
  gfx->fillRect(0, 0, SW, 70, RGB565_BLACK);
  centerText("HOLOWATCH", 10, 2, gfx->color565(120, 200, 255));

  // BLE status
  char bleBuf[40];
  if (bleConnected) snprintf(bleBuf, sizeof(bleBuf), "Bluetooth: CONNECTED");
  else snprintf(bleBuf, sizeof(bleBuf), "Bluetooth: pairing...");
  centerText(bleBuf, 34, 2, bleConnected ? gfx->color565(80, 255, 140) : gfx->color565(255, 200, 80));

  // Wi-Fi/OTA small
  centerText(otaStatus.c_str(), 54, 1, gfx->color565(160, 160, 160));
}

// ---------- Clock ----------
const char *TIMEZONE = "CST6CDT,M3.2.0,M11.1.0";   // US Central
int lastMinuteDrawn = -1;

void drawClock() {
  gfx->fillRect(34, 84, 398, 72, RGB565_BLACK);
  struct tm t;
  if (getLocalTime(&t, 0)) {
    char buf[24];
    int h = t.tm_hour % 12; if (h == 0) h = 12;
    snprintf(buf, sizeof(buf), "%d:%02d", h, t.tm_min);
    centerText(buf, 88, 7, RGB565_WHITE);
    strftime(buf, sizeof(buf), "%a %b %d", &t);
    char line[40];
    snprintf(line, sizeof(line), "%s  %s", t.tm_hour < 12 ? "AM" : "PM", buf);
    centerText(line, 148, 1, gfx->color565(120, 200, 255));
    lastMinuteDrawn = t.tm_min;
  } else {
    centerText("--:--", 88, 7, gfx->color565(90, 90, 90));
    centerText(wifiReady ? "syncing time..." : "connect Wi-Fi for time", 148, 1, gfx->color565(160, 160, 160));
  }
}

void drawMainUi() {
  gfx->fillScreen(RGB565_BLACK);
  drawStatusBar();

  // "Now playing" area (honest: no track metadata over BLE HID)
  gfx->drawRoundRect(28, 80, 410, 110, 16, gfx->color565(60, 80, 120));
  drawClock();
  centerText(lastAction.c_str(), 164, 2, gfx->color565(120, 220, 255));

  for (int i = 0; i < 5; i++) drawRoundButton(buttons[i], false);

  centerText("Flick wrist: prev/next", 446, 1, gfx->color565(140, 140, 140));
  lastBleDrawn = bleConnected ? 1 : 0;
  lastWifiDrawn = wifiReady ? 1 : 0;
}

void showAction(const char *msg) {
  lastAction = msg;
  lastActionMs = millis();
  gfx->fillRect(60, 158, 346, 24, RGB565_BLACK);
  centerText(lastAction.c_str(), 164, 2, gfx->color565(120, 220, 255));
}

void flashButton(int idx) {
  if (idx < 0 || idx >= 5) return;
  drawRoundButton(buttons[idx], true);
  delay(80);
  drawRoundButton(buttons[idx], false);
}

void sendMediaKey(uint8_t key) {
  if (!bleConnected || !inputMedia) {
    showAction("Not connected (pair BT)");
    return;
  }
  uint8_t report[1] = { key };
  inputMedia->setValue(report, 1);
  inputMedia->notify();
  delay(30);
  uint8_t release[1] = { 0x00 };
  inputMedia->setValue(release, 1);
  inputMedia->notify();
}

void handleAction(uint8_t key, const char *name, int btnIdx) {
  showAction(name);
  flashButton(btnIdx);
  sendMediaKey(key);
}

// ---------- OTA ----------
void checkForUpdate() {
  if (WiFi.status() != WL_CONNECTED) return;
  otaStatus = "WiFi: checking update...";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(8000);
  if (!http.begin(client, VERSION_URL)) { otaStatus = "WiFi: update check failed"; return; }
  int code = http.GET();
  if (code != 200) { http.end(); otaStatus = "WiFi: connected"; return; }
  int latest = http.getString().toInt();
  http.end();
  if (latest <= FW_VERSION) { otaStatus = "WiFi: up to date"; return; }

  char buf[32];
  snprintf(buf, sizeof(buf), "v%d -> v%d", FW_VERSION, latest);
  gfx->fillScreen(RGB565_BLACK);
  centerText("Updating firmware", 180, 2, RGB565_WHITE);
  centerText(buf, 220, 2, gfx->color565(120, 200, 255));
  centerText("Do not unplug", 260, 2, RGB565_DARKGREY);

  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(true);
  httpUpdate.onProgress([](int cur, int total){
    if (total <= 0) return;
    int w=300,h=16,x=(SW-w)/2,y=320;
    gfx->drawRoundRect(x,y,w,h,6,RGB565_WHITE);
    int fill = (int)((long)(w-6)*cur/total);
    gfx->fillRoundRect(x+3,y+3,fill,h-6,4,gfx->color565(120,200,255));
  });
  t_httpUpdate_return r = httpUpdate.update(client, FIRMWARE_URL);
  if (r == HTTP_UPDATE_FAILED) {
    otaStatus = "WiFi: update failed";
    drawMainUi();
  }
}

// ---------- BLE setup ----------
void setupBle() {
  BLEDevice::init("HoloWatch");
  BLEServer *pServer = BLEDevice::createServer();
  pServer->setCallbacks(new BleCallbacks());

  hid = new BLEHIDDevice(pServer);
  inputMedia = hid->inputReport(REPORT_ID_MEDIA);
  inputMedia->setCallbacks(new OutputCallbacks());

  hid->manufacturer()->setValue("Nova");
  hid->pnp(0x02, 0xe502, 0xa111, 0x0210);
  hid->hidInfo(0x00, 0x01);

  BLESecurity *pSecurity = new BLESecurity();
  pSecurity->setAuthenticationMode(ESP_LE_AUTH_BOND);

  hid->reportMap((uint8_t*)reportMap, sizeof(reportMap));
  hid->startServices();

  BLEAdvertising *pAdvertising = pServer->getAdvertising();
  pAdvertising->setAppearance(HID_KEYBOARD);
  pAdvertising->addServiceUUID(hid->hidService()->getUUID());
  pAdvertising->setScanResponse(true);
  pAdvertising->start();
  bleAdvertising = true;
}

// ---------- Touch ----------
int hitButton(int16_t x, int16_t y) {
  for (int i = 0; i < 5; i++) {
    Btn &b = buttons[i];
    if (x >= b.x && x <= b.x + b.w && y >= b.y && y <= b.y + b.h) return i;
  }
  return -1;
}

void handleTouch() {
  if (!touchReady) return;
  if (!takeTouchInterrupt()) return;
  int16_t x[2] = {0,0}, y[2] = {0,0};
  uint8_t n = touch.getPoint(x, y, 1);
  if (n < 1) return;
  int16_t tx = x[0];
  int16_t ty = y[0];
  // clamp to screen
  if (tx < 0) tx = 0; if (tx >= SW) tx = SW-1;
  if (ty < 0) ty = 0; if (ty >= SH) ty = SH-1;

  int idx = hitButton(tx, ty);
  if (idx < 0) return;
  Btn &b = buttons[idx];
  handleAction(b.key, b.label, idx);
  delay(150); // simple debounce
}

// ---------- Gesture (IMU) ----------
float lastAx = 0;
uint32_t lastGestureMs = 0;
const uint32_t GESTURE_COOLDOWN_MS = 800;

void handleGesture() {
  if (!imuReady) return;
  if (!qmi.getDataReady()) return;
  IMUdata acc;
  if (!qmi.getAccelerometer(acc.x, acc.y, acc.z)) return;
  float ax = acc.x;
  // simple wrist flick detection on X axis
  uint32_t now = millis();
  if (now - lastGestureMs < GESTURE_COOLDOWN_MS) { lastAx = ax; return; }
  float delta = ax - lastAx;
  if (delta > 1.2f && fabsf(ax) > 0.8f) {
    lastGestureMs = now;
    handleAction(MEDIA_NEXT, "Gesture: NEXT", 2);
  } else if (delta < -1.2f && fabsf(ax) > 0.8f) {
    lastGestureMs = now;
    handleAction(MEDIA_PREV, "Gesture: PREV", 0);
  }
  lastAx = ax;
}

// ---------- Setup / loop ----------
void setup() {
  Serial.begin(115200);
  Wire.begin(IIC_SDA, IIC_SCL);

  if (!gfx->begin()) Serial.println("gfx->begin() failed!");
  gfx->fillScreen(RGB565_BLACK);
  gfx->setBrightness(255);

  // PMU / power button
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

  // IMU
  imuReady = qmi.begin(Wire, QMI8658_L_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (imuReady) {
    qmi.configAccelerometer(SensorQMI8658::ACC_RANGE_4G, SensorQMI8658::ACC_ODR_125Hz, SensorQMI8658::LPF_MODE_0);
    qmi.enableAccelerometer();
  } else {
    Serial.println("QMI8658 not found");
  }

  // Touch
  pinMode(TP_RESET, OUTPUT);
  digitalWrite(TP_RESET, LOW);
  delay(30);
  digitalWrite(TP_RESET, HIGH);
  delay(50);
  touch.setPins(TP_RESET, TP_INT);
  touchReady = touch.begin(Wire, CST92XX_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (touchReady) {
    touch.setMaxCoordinates(LCD_WIDTH, LCD_HEIGHT);
    touch.setMirrorXY(true, true); // match Waveshare panel orientation
    pinMode(TP_INT, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(TP_INT), onTouchInterrupt, FALLING);
  } else {
    Serial.println("Touch not found");
  }

  drawMainUi();
  showAction("Starting BLE...");

  // BLE (works without Wi-Fi)
  setupBle();
  showAction("BLE ready - pair 'HoloWatch'");

  // Wi-Fi for OTA only (non-blocking; no captive portal blocking the controller UI)
  uint64_t mac = ESP.getEfuseMac();
  snprintf(apPass, sizeof(apPass), "%08lu", (unsigned long)(10000000UL + (uint32_t)(mac % 90000000ULL)));
  WiFi.mode(WIFI_STA);
  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(180);
  wm.setConnectTimeout(10);
  // Try saved Wi-Fi; if none, start config portal in background but keep UI usable.
  if (wm.autoConnect("HoloWatch-Setup", apPass)) {
    wifiReady = true;
    configTzTime(TIMEZONE, "pool.ntp.org", "time.nist.gov");
    otaStatus = "WiFi: connected (OTA on)";
  } else {
    wifiReady = false;
    otaStatus = String("WiFi setup: HoloWatch-Setup pw: ") + apPass;
  }

  drawMainUi();
  if (wifiReady) checkForUpdate();
  lastCheck = millis();
}

void loop() {
  // PWR button: short press toggles screen, long press (4s) is hardware power off
  if (pmuReady) {
    PMU.getIrqStatus();
    if (PMU.isPekeyShortPressIrq()) {
      displayOn = !displayOn;
      gfx->setBrightness(displayOn ? 255 : 0);
      if (displayOn) drawMainUi();
      PMU.clearIrqStatus();
    } else {
      PMU.clearIrqStatus();
    }
  }

  wm.process(); // non-blocking WiFiManager portal/connection handling
  if (!wifiReady && WiFi.status() == WL_CONNECTED) {
    wifiReady = true;
    configTzTime(TIMEZONE, "pool.ntp.org", "time.nist.gov");
    otaStatus = "WiFi: connected (OTA on)";
    drawMainUi();
    checkForUpdate();
    lastCheck = millis();
  }

  if (wifiReady && (millis() - lastCheck > CHECK_EVERY_MS)) {
    lastCheck = millis();
    checkForUpdate();
    if (displayOn) drawMainUi();
  }

  if (displayOn) {
    handleTouch();
    handleGesture();

    // refresh status bar occasionally (BLE/WiFi changes)
    if (millis() - lastUiMs > 1000) {
      lastUiMs = millis();
      struct tm t;
      bool have = getLocalTime(&t, 0);
      if ((have && t.tm_min != lastMinuteDrawn) || (!have && lastMinuteDrawn != -1)) drawClock();
      int b = bleConnected ? 1 : 0;
      int w = wifiReady ? 1 : 0;
      if (b != lastBleDrawn || w != lastWifiDrawn) {
        drawStatusBar();
        // redraw info area action
        gfx->fillRect(60, 158, 346, 24, RGB565_BLACK);
        centerText(lastAction.c_str(), 164, 2, gfx->color565(120, 220, 255));
        lastBleDrawn = b;
        lastWifiDrawn = w;
      }
    }
  } else {
    delay(30);
  }

  delay(10);
}
