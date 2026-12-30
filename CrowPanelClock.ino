// CrowPanel 7.0" (DIS08070H, v3.0) analog/digital clock. Tap the screen to switch.
// Smooth (anti-aliased) Inter fonts live in clock_fonts.h, in this same folder.
// Board settings: ESP32S3 Dev Module, PSRAM: OPI, Flash 4MB, Partition: Huge APP,
// Upload speed 460800 (921600 fails on this board's USB chip).
// The clock starts at the time the sketch was compiled, so upload right after compiling.

#include <SD.h>      // before LovyanGFX so it can draw images from files
#include <SPI.h>
#include <vector>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include <lgfx/v1/platforms/esp32s3/Panel_RGB.hpp>
#include <lgfx/v1/platforms/esp32s3/Bus_RGB.hpp>
#include <driver/i2c.h>
#include <Wire.h>
#include <time.h>
#include <sys/time.h>
#include <math.h>
#include <WiFi.h>
#include <Preferences.h>
#include <esp_sntp.h>
#include <NimBLEDevice.h>     // Library Manager: "NimBLE-Arduino" by h2zero (2.x)
#include "secrets.h"
#include "clock_fonts.h"   // smooth fonts

// The large smooth digits need ~11 KB of stack per glyph while drawing; the default loop stack is 8 KB.
SET_LOOP_TASK_STACK_SIZE(32 * 1024);

const char* TZ_INFO = "EST5EDT,M3.2.0,M11.1.0";

// Display + touch config, taken from Elecrow's v3.0 7" gfx_conf.h
class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_RGB _panel;
  lgfx::Bus_RGB _bus;
  lgfx::Light_PWM _light;
  lgfx::Touch_GT911 _touch;
public:
  LGFX() {
    { auto c = _panel.config();
      c.memory_width = 800; c.memory_height = 480;
      c.panel_width = 800;  c.panel_height = 480;
      c.offset_x = 0; c.offset_y = 0;
      _panel.config(c); }
    { auto c = _bus.config();
      c.panel = &_panel;
      c.pin_d0 = 15; c.pin_d1 = 7;  c.pin_d2 = 6;  c.pin_d3 = 5;  c.pin_d4 = 4;
      c.pin_d5 = 9;  c.pin_d6 = 46; c.pin_d7 = 3;  c.pin_d8 = 8;  c.pin_d9 = 16; c.pin_d10 = 1;
      c.pin_d11 = 14; c.pin_d12 = 21; c.pin_d13 = 47; c.pin_d14 = 48; c.pin_d15 = 45;
      c.pin_henable = 41; c.pin_vsync = 40; c.pin_hsync = 39; c.pin_pclk = 0;
      c.freq_write = 12000000;
      c.hsync_polarity = 0; c.hsync_front_porch = 40; c.hsync_pulse_width = 48; c.hsync_back_porch = 40;
      c.vsync_polarity = 0; c.vsync_front_porch = 1;  c.vsync_pulse_width = 31; c.vsync_back_porch = 13;
      c.pclk_active_neg = 1; c.de_idle_high = 0; c.pclk_idle_high = 0;
      _bus.config(c);
      _panel.setBus(&_bus); }
    { auto c = _light.config();
      c.pin_bl = 2;
      _light.config(c);
      _panel.light(&_light); }
    { auto c = _touch.config();
      c.x_min = 0; c.x_max = 799;
      c.y_min = 0; c.y_max = 479;
      c.pin_int = -1;
      c.pin_rst = -1;
      c.bus_shared = true;
      c.offset_rotation = 0;
      c.i2c_port = I2C_NUM_1;
      c.pin_sda = 19;
      c.pin_scl = 20;
      c.freq = 400000;
      c.i2c_addr = 0x14;
      _touch.config(c);
      _panel.setTouch(&_touch); }
    setPanel(&_panel);
  }
};

LGFX tft;
LGFX_Sprite canvas(&tft);   // clock screens are drawn here, then shown in one go
LGFX_Sprite bg(&tft);       // the current photo, already dimmed
LGFX_Sprite dialBg(&tft);   // photo + analog dial (ticks, numerals), rebuilt when the photo changes

const int CX = 400;
const int CY = 240;
const int R  = 228;

// Screens cycled by tapping. The countdown is shown at startup.
enum ClockView { VIEW_COUNTDOWN, VIEW_PERCENT, VIEW_ANALOG, VIEW_DIGITAL, VIEW_COUNT };
int view = VIEW_COUNTDOWN;
int lastMin = -1;
bool wasTouched = false;
int lastSec = -1;
bool needRedraw = true;

enum Screen { SCREEN_CLOCK, SCREEN_SETTINGS, SCREEN_DATE, SCREEN_WIFI, SCREEN_KEYBOARD, SCREEN_OPTIONS, SCREEN_TIME };
Screen screen = SCREEN_CLOCK;

// Gear button, bottom right
const int GEAR_X = 772, GEAR_Y = 452, GEAR_R = 13;
// Back button on the settings screen, top left
const int BACK_X = 20, BACK_Y = 20, BACK_W = 140, BACK_H = 60;
uint8_t touchFound = 0;

// Saved settings (kept in flash, survive power-off)
Preferences prefs;
int brightnessPct = 100;              // 10-100
int retY = 0, retM = 0, retD = 0;     // retirement target date, 0 = not set
int startY = 0, startM = 0, startD = 0;  // date started (career start), 0 = not set
bool pickingStart = false;            // date picker is editing Date started (else Target Date)
int pickY, pickM, pickD;              // date being edited in the picker
String wifiSsid, wifiPass;            // saved network (defaults from secrets.h)
volatile bool timeSynced = false;
volatile time_t lastSyncT = 0;        // when the internet time last arrived
bool manualTime = false;              // clock was set by hand; internet sync is stopped
int tpH = 0, tpM = 0;                 // time being edited in the Set time picker (hour 0-23)
bool sweep = true;                    // smooth sweeping second hand, or ticking
bool use24h = false;                  // 24-hour digital clock
uint32_t lastFrameMs = 0;

void onTimeSync(struct timeval *tv) {
  timeSynced = true;
  lastSyncT = tv ? tv->tv_sec : time(nullptr);
  Serial.println("internet time received");
}

// Smooth font in roughly the old built-in sizes: 2 small, 3 normal, 4 large, 5 title.
void useFont(LovyanGFX& d, int size) {
  d.unloadFont();
  if (size <= 3) d.loadFont(FONT_SMALL);
  else           d.loadFont(FONT_MEDIUM);
  d.setTextSize(size == 2 || size == 4 ? 0.75f : 1.0f);
}

// Connect in the background; the clock keeps running from compile time until then.
void startWifiTime() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  sntp_set_time_sync_notification_cb(onTimeSync);
  configTzTime(TZ_INFO, "pool.ntp.org", "time.nist.gov", "time.google.com");
}

void pcaWrite(byte reg, byte val) {
  Wire.beginTransmission(0x18);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
}

bool i2cPresent(byte a) {
  Wire.beginTransmission(a);
  return Wire.endTransmission() == 0;
}

// Elecrow's v3.0 touch power-up: PCA9557 IO0 = GT911 reset, IO1 = GT911 INT.
// Returns the address the touch chip answers on, or 0 if it doesn't answer.
uint8_t touchPowerUp() {
  Wire.begin(19, 20);
  pcaWrite(2, 0x00);   // no polarity inversion
  pcaWrite(1, 0x00);   // IO0, IO1 low
  pcaWrite(3, 0xFC);   // IO0, IO1 outputs
  delay(20);
  pcaWrite(1, 0x01);   // release reset
  delay(100);
  pcaWrite(3, 0xFE);   // INT back to input
  delay(100);
  if (i2cPresent(0x14)) return 0x14;
  if (i2cPresent(0x5D)) return 0x5D;
  return 0;
}

void polar(float deg, float r, int &x, int &y) {
  float a = deg * M_PI / 180.0f;
  x = CX + (int)roundf(r * sinf(a));
  y = CY - (int)roundf(r * cosf(a));
}

void polarF(float deg, float r, float &x, float &y) {
  float a = deg * M_PI / 180.0f;
  x = CX + r * sinf(a);
  y = CY - r * cosf(a);
}

// Tapered, anti-aliased hand with a thin dark edge so it shows on the dial.
void drawHand(float deg, float len, float tail, float wBase, float wTip, uint16_t color) {
  float x1, y1, x0, y0;
  polarF(deg, len, x1, y1);
  polarF(deg + 180, tail, x0, y0);
  canvas.drawWedgeLine(x0, y0, x1, y1, wBase / 2 + 1.5f, wTip / 2 + 1.5f, TFT_BLACK);
  canvas.drawWedgeLine(x0, y0, x1, y1, wBase / 2, wTip / 2, color);
}

// ---------- photo background from the SD card ----------
const int SD_MOSI = 11, SD_MISO = 13, SD_SCK = 12, SD_CS = 10;   // from Elecrow's SD example
// Refresh button, bottom left: shows another random photo
const int REFRESH_X = 28, REFRESH_Y = 452, REFRESH_R = 13;
SPIClass sdSpi(FSPI);
bool sdOk = false;
std::vector<String> photos;
String photoName = "";
int photoDay = -1;        // day of year the photo was picked; a new one comes at midnight

bool hasExt(const String& n, const char* e) {
  String l = n; l.toLowerCase();
  return l.endsWith(e);
}

void findPhotos(const char* dir, int depth) {
  File d = SD.open(dir);
  if (!d || !d.isDirectory()) return;
  for (File f = d.openNextFile(); f; f = d.openNextFile()) {
    String name = f.name();                     // name only, no folder
    String path = String(dir) + (strcmp(dir, "/") ? "/" : "") + name;
    if (name.startsWith(".")) { f.close(); continue; }   // macOS "._" files, hidden folders
    if (f.isDirectory()) {
      f.close();
      if (depth < 4) findPhotos(path.c_str(), depth + 1);
      continue;
    }
    if (hasExt(name, ".jpg") || hasExt(name, ".jpeg") || hasExt(name, ".png") || hasExt(name, ".bmp"))
      photos.push_back(path);
    f.close();
  }
  d.close();
}

void startSD() {
  sdSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  sdOk = SD.begin(SD_CS, sdSpi, 40000000);
  if (!sdOk) { Serial.println("sd: no card found"); return; }
  Serial.printf("sd: card %llu MB\n", SD.cardSize() / (1024 * 1024));
  findPhotos("/", 0);
  Serial.printf("sd: %d photos found\n", (int)photos.size());
  for (int i = 0; i < (int)photos.size() && i < 5; i++) Serial.printf("sd:   %s\n", photos[i].c_str());
}

uint16_t be16(const uint8_t* b) { return (b[0] << 8) | b[1]; }

// Image width/height from the file header. For JPEG, progressive files are refused
// (the decoder can't draw them).
bool photoSize(const String& path, int& w, int& h, bool& progressive) {
  progressive = false;
  File f = SD.open(path);
  if (!f) return false;
  uint8_t b[32];
  bool ok = false;
  if (hasExt(path, ".png")) {
    if (f.read(b, 24) == 24) { w = (b[16] << 24) | (b[17] << 16) | (b[18] << 8) | b[19];
                               h = (b[20] << 24) | (b[21] << 16) | (b[22] << 8) | b[23]; ok = true; }
  } else if (hasExt(path, ".bmp")) {
    if (f.read(b, 26) == 26) { w = *(int32_t*)(b + 18); h = abs(*(int32_t*)(b + 22)); ok = true; }
  } else {                                           // JPEG: walk the markers to the frame header
    if (f.read(b, 2) == 2 && b[0] == 0xFF && b[1] == 0xD8) {
      while (f.available()) {
        int c = f.read();
        if (c != 0xFF) continue;
        int m = f.read();
        while (m == 0xFF) m = f.read();
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) continue;
        if (f.read(b, 2) != 2) break;
        int len = be16(b);
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
          if (f.read(b, 5) != 5) break;
          h = be16(b + 1); w = be16(b + 3);
          progressive = (m == 0xC2 || m == 0xC6 || m == 0xCA || m == 0xCE);
          ok = true;
          break;
        }
        f.seek(f.position() + len - 2);
      }
    }
  }
  f.close();
  return ok && w > 0 && h > 0;
}

// Darken the photo so white text stays readable on top of it. pct = brightness kept.
void dimSprite(LGFX_Sprite& s, int pct) {
  uint16_t* p = (uint16_t*)s.getBuffer();
  int n = s.width() * s.height();
  for (int i = 0; i < n; i++) {
    uint16_t c = __builtin_bswap16(p[i]);             // sprite stores RGB565 byte-swapped
    int r = ((c >> 11) & 0x1F) * pct / 100, g = ((c >> 5) & 0x3F) * pct / 100, b = (c & 0x1F) * pct / 100;
    p[i] = __builtin_bswap16((r << 11) | (g << 5) | b);
  }
}

// Darken a circle of the canvas (behind the analog dial).
void dimCircle(LGFX_Sprite& s, int cx, int cy, int r, int pct) {
  uint16_t* p = (uint16_t*)s.getBuffer();
  int W = s.width();
  for (int y = cy - r; y <= cy + r; y++) {
    int dx = (int)sqrtf((float)(r * r - (y - cy) * (y - cy)));
    uint16_t* row = p + y * W;
    for (int x = cx - dx; x <= cx + dx; x++) {
      uint16_t c = __builtin_bswap16(row[x]);
      int rr = ((c >> 11) & 0x1F) * pct / 100, g = ((c >> 5) & 0x3F) * pct / 100, b = (c & 0x1F) * pct / 100;
      row[x] = __builtin_bswap16((rr << 11) | (g << 5) | b);
    }
  }
}

// Pick a random photo, scale it to fill the screen (cropping the edges) and dim it.
bool loadRandomPhoto() {
  time_t n = time(nullptr); struct tm lt; localtime_r(&n, &lt);
  photoDay = lt.tm_yday;
  if (!sdOk || photos.empty()) { buildDialBg(); return false; }
  for (int tries = 0; tries < 6; tries++) {
    const String& path = photos[esp_random() % photos.size()];
    int w, h; bool prog;
    if (!photoSize(path, w, h, prog)) { Serial.printf("photo: can't read %s\n", path.c_str()); continue; }
    if (prog) { Serial.printf("photo: skipping progressive JPEG %s\n", path.c_str()); continue; }
    float z = max(800.0f / w, 480.0f / h);
    uint32_t t0 = millis();
    bg.fillScreen(TFT_BLACK);
    bool ok;
    if (hasExt(path, ".png"))      ok = bg.drawPngFile(SD, path.c_str(), 0, 0, 800, 480, 0, 0, z, z, middle_center);
    else if (hasExt(path, ".bmp")) ok = bg.drawBmpFile(SD, path.c_str(), 0, 0, 800, 480, 0, 0, z, z, middle_center);
    else                           ok = bg.drawJpgFile(SD, path.c_str(), 0, 0, 800, 480, 0, 0, z, z, middle_center);
    Serial.printf("photo: %s %dx%d %s in %lu ms\n", path.c_str(), w, h, ok ? "shown" : "FAILED", millis() - t0);
    if (!ok) continue;
    dimSprite(bg, 55);
    photoName = path;
    buildDialBg();
    return true;
  }
  bg.fillScreen(TFT_BLACK);
  buildDialBg();
  return false;
}

// Text with a dark outline, readable on any photo.
void outlinedOn(LGFX_Sprite& sp, const String& s, int x, int y, uint16_t color, int d = 2) {
  sp.setTextColor(TFT_BLACK);
  for (int dx = -d; dx <= d; dx += d)
    for (int dy = -d; dy <= d; dy += d)
      if (dx || dy) sp.drawString(s, x + dx, y + dy);
  sp.setTextColor(color);
  sp.drawString(s, x, y);
}
void outlinedString(const String& s, int x, int y, uint16_t color, int d = 2) {
  outlinedOn(canvas, s, x, y, color, d);
}

// Days left until the retirement target date (0 once it has passed), or -1 if no date is set.
long daysToRetirement() {
  if (!retY) return -1;
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  time_t today = dateAt(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
  long days = lround(difftime(dateAt(retY, retM, retD), today) / 86400.0);
  return days < 0 ? 0 : days;
}

// Days until retirement, upper left corner of the analog and digital clocks.
void drawDaysCorner(LGFX_Sprite& sp, long days) {
  if (days < 0) return;                        // no target date set
  sp.setTextDatum(top_left);
  sp.loadFont(FONT_MEDIUM);
  outlinedOn(sp, String(days), 18, 12, TFT_CYAN);
  sp.loadFont(FONT_SMALL);
  outlinedOn(sp, days == 1 ? "day until" : "days until", 18, 62, TFT_WHITE);
  outlinedOn(sp, "retirement", 18, 90, TFT_WHITE);
  sp.unloadFont();
}

// The parts of the analog face that rarely change (dial, days until retirement): drawn
// into dialBg when the photo or the day count changes, so the sweep stays smooth.
long dialDays = -1;       // day count currently drawn in dialBg
void buildDialBg() {
  bg.pushSprite(&dialBg, 0, 0);
  dimCircle(dialBg, CX, CY, R, 45);            // darker dial on top of the photo
  dialBg.drawCircle(CX, CY, R + 4, 0x8410);
  dialBg.drawCircle(CX, CY, R + 5, 0x8410);
  for (int i = 0; i < 60; i++) {
    float x0, y0, x1, y1;
    bool hour = (i % 5 == 0);
    polarF(i * 6, R - (hour ? 22 : 10), x0, y0);
    polarF(i * 6, R - 2, x1, y1);
    if (hour) dialBg.drawWideLine(x0, y0, x1, y1, 2.5f, TFT_WHITE);
    else      dialBg.drawWideLine(x0, y0, x1, y1, 0.8f, 0xC618);
  }
  dialBg.loadFont(FONT_NUMERAL);
  dialBg.setTextDatum(middle_center);
  for (int h = 1; h <= 12; h++) {
    float x, y;
    polarF(h * 30, R - 52, x, y);
    outlinedOn(dialBg, String(h), (int)x, (int)y, TFT_WHITE, 1);
  }
  dialBg.unloadFont();
  dialDays = daysToRetirement();
  drawDaysCorner(dialBg, dialDays);
}

void drawAnalog(const struct tm &t, float fracSec) {
  if (daysToRetirement() != dialDays) buildDialBg();   // new day, or target date changed
  dialBg.pushSprite(&canvas, 0, 0);
  float sec  = t.tm_sec + (sweep ? fracSec : 0);
  float min  = t.tm_min + sec / 60.0f;
  float hour = (t.tm_hour % 12) + min / 60.0f;

  drawHand(hour * 30, 115, 14, 8.0f, 4.0f, TFT_WHITE);
  drawHand(min * 6,   175, 16, 6.0f, 2.5f, TFT_CYAN);
  drawHand(sec * 6,   195, 32, 2.5f, 1.2f, TFT_RED);

  canvas.fillSmoothCircle(CX, CY, 9, TFT_RED);
  canvas.fillSmoothCircle(CX, CY, 4, TFT_BLACK);
}

void drawDigital(const struct tm &t) {
  char timeStr[16], ampm[4], dateStr[40];
  strftime(timeStr, sizeof(timeStr), use24h ? "%H:%M:%S" : "%I:%M:%S", &t);
  strftime(ampm, sizeof(ampm), "%p", &t);
  strftime(dateStr, sizeof(dateStr), "%A, %B %d, %Y", &t);
  const char* tstr = (!use24h && timeStr[0] == '0') ? timeStr + 1 : timeStr;

  canvas.setTextDatum(baseline_center);
  canvas.loadFont(FONT_TIME);
  outlinedString(tstr, 400, use24h ? 270 : 264, TFT_CYAN, 3);   // clear of the days corner
  canvas.loadFont(FONT_MEDIUM);
  if (!use24h) outlinedString(ampm, 400, 330, TFT_ORANGE);
  outlinedString(dateStr, 400, 410, TFT_WHITE);
  canvas.unloadFont();
  drawDaysCorner(canvas, daysToRetirement());
}

void drawGear(int cx, int cy, int r, uint16_t color) {
  canvas.fillCircle(cx, cy, r + 4, TFT_BLACK);        // dark backing so it shows on photos
  for (int i = 0; i < 8; i++) {                 // 8 teeth
    float a = i * 45 * M_PI / 180.0f;
    int x0 = cx + (int)roundf((r * 0.55f) * cosf(a)), y0 = cy + (int)roundf((r * 0.55f) * sinf(a));
    int x1 = cx + (int)roundf(r * cosf(a)),          y1 = cy + (int)roundf(r * sinf(a));
    canvas.drawWideLine(x0, y0, x1, y1, r * 0.42f, color);
  }
  canvas.fillCircle(cx, cy, (int)(r * 0.75f), color);  // body
  canvas.fillCircle(cx, cy, (int)(r * 0.32f), TFT_BLACK);   // hole
}

bool inRect(int x, int y, int rx, int ry, int rw, int rh, int pad = 0) {
  return x >= rx - pad && x < rx + rw + pad && y >= ry - pad && y < ry + rh + pad;
}

bool inRefresh(int x, int y) { return x <= REFRESH_X + 45 && y >= REFRESH_Y - 45; }

// Circular arrow (refresh) icon.
void drawRefresh(LovyanGFX& d, int cx, int cy, int r, uint16_t color) {
  d.fillCircle(cx, cy, r + 4, TFT_BLACK);                    // dark backing so it shows on photos
  d.fillArc(cx, cy, r - 3, r, 60, 360, color);              // ring with a gap at the lower right
  int ax = cx + r - 1;                                       // arrowhead at 3 o'clock, pointing down
  d.fillTriangle(ax - 6, cy - 1, ax + 6, cy - 1, ax, cy + 7, color);
}

bool inGear(int x, int y) {        // hit area bigger than the icon, for a fingertip
  return x >= GEAR_X - 45 && y >= GEAR_Y - 45;
}

bool inBack(int x, int y) { return inRect(x, y, BACK_X, BACK_Y, BACK_W, BACK_H, 10); }

// ---------- saved settings ----------
const char* MONTHS[] = {"January","February","March","April","May","June",
                        "July","August","September","October","November","December"};

int daysIn(int m, int y) {
  static const int d[] = {31,28,31,30,31,30,31,31,30,31,30,31};
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
  return d[m - 1];
}

void applyBrightness() { tft.setBrightness(brightnessPct * 255 / 100); }

void loadSettings() {
  prefs.begin("clock", false);
  brightnessPct = prefs.getUChar("bright", 100);
  retY = prefs.getUShort("retY", 0);
  retM = prefs.getUChar("retM", 0);
  retD = prefs.getUChar("retD", 0);
  startY = prefs.getUShort("stY", 0);
  startM = prefs.getUChar("stM", 0);
  startD = prefs.getUChar("stD", 0);
  wifiSsid = prefs.getString("ssid", WIFI_SSID);
  wifiPass = prefs.getString("pass", WIFI_PASS);
  sweep    = prefs.getBool("sweep", true);
  use24h   = prefs.getBool("h24", false);
}

String dateText(int y, int m, int d) {
  if (!y) return "Not set";
  return String(MONTHS[m - 1]) + " " + d + ", " + y;
}
String retirementText() { return dateText(retY, retM, retD); }
String startText() { return dateText(startY, startM, startD); }

// ---------- settings screen ----------
// Rows
const int ROW_X = 60, ROW_W = 680;
const int BRI_Y = 92, BRI_H = 90;       // brightness row (with slider)
const int RET_Y = 190, RET_H = 62;      // retirement target date row
const int WIFI_Y = 260, WIFI_H = 62;    // wi-fi status row
const int START_Y = 330, START_H = 62;  // date started row
const int OPT_Y = 400, OPT_H = 62;      // clock options row
const int SL_X0 = 100, SL_X1 = 700, SL_Y = BRI_Y + 64;   // slider track

void drawBrightnessRow() {
  tft.fillRoundRect(ROW_X, BRI_Y, ROW_W, BRI_H, 12, 0x2124);
  useFont(tft, 3);
  tft.setTextColor(TFT_WHITE);
  tft.setTextDatum(middle_left);
  tft.drawString("Brightness", 90, BRI_Y + 26);
  tft.setTextDatum(middle_right);
  tft.setTextColor(TFT_CYAN);
  tft.drawString(String(brightnessPct) + "%", 710, BRI_Y + 26);
  int kx = SL_X0 + (brightnessPct - 10) * (SL_X1 - SL_X0) / 90;
  tft.fillRoundRect(SL_X0, SL_Y - 4, SL_X1 - SL_X0, 8, 4, 0x4208);
  tft.fillRoundRect(SL_X0, SL_Y - 4, kx - SL_X0, 8, 4, TFT_CYAN);
  tft.fillCircle(kx, SL_Y, 14, TFT_WHITE);
}

void drawRow(int y, int h, const char* label, const String& value, bool chevron) {
  tft.fillRoundRect(ROW_X, y, ROW_W, h, 12, 0x2124);
  useFont(tft, 3);
  tft.setTextColor(TFT_WHITE);
  tft.setTextDatum(middle_left);
  tft.drawString(label, 90, y + h / 2);
  tft.setTextDatum(middle_right);
  tft.setTextColor(TFT_CYAN);
  tft.drawString(value, chevron ? 680 : 710, y + h / 2);
  if (chevron) {
    tft.setTextColor(0x8410);
    tft.drawString(">", 712, y + h / 2);
  }
}

void drawSettings() {
  tft.fillScreen(0x10A2);
  tft.fillRoundRect(BACK_X, BACK_Y, BACK_W, BACK_H, 12, 0x4208);
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  useFont(tft, 3);
  tft.drawString("< Back", BACK_X + BACK_W / 2, BACK_Y + BACK_H / 2);
  useFont(tft, 5);
  tft.drawString("Settings", 400, 50);

  drawBrightnessRow();
  drawRow(RET_Y, RET_H, "Target Date:", retirementText(), true);
  drawRow(WIFI_Y, WIFI_H, "Wi-Fi", WiFi.status() == WL_CONNECTED ? WiFi.SSID() : String("Not connected"), true);
  drawRow(START_Y, START_H, "Date started:", startText(), true);
  drawRow(OPT_Y, OPT_H, "Clock options", "", true);
}

// ---------- Bluetooth: take the time from a paired iPhone ----------
// The clock advertises for 2 minutes after "Phone time" is tapped. When the iPhone connects
// (nRF Connect / LightBlue, or Settings > Bluetooth) the clock asks it to pair; once the link
// is encrypted it reads the iPhone's Current Time Service (0x1805 / 0x2A2B) and sets the clock.
// Only the time is read. Pairing needs a tap on the phone, so nothing happens without its owner.
const uint32_t BLE_WINDOW_MS = 120000;
bool bleStarted = false, bleAdvertising = false;
uint32_t bleUntil = 0;
String bleStatus = "";
volatile bool bleGotTime = false;
volatile bool bleFailed = false;
volatile uint8_t bleCts[10];
volatile bool bleNeedRedraw = false;
uint16_t bleSvcStart = 0, bleSvcEnd = 0;

static const ble_uuid16_t CTS_SVC = BLE_UUID16_INIT(0x1805);
static const ble_uuid16_t CTS_CUR = BLE_UUID16_INIT(0x2A2B);

static int bleOnRead(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *) {
  if (err->status == 0 && attr && OS_MBUF_PKTLEN(attr->om) >= 7) {
    uint8_t b[10] = {0};
    os_mbuf_copydata(attr->om, 0, min<int>(OS_MBUF_PKTLEN(attr->om), 10), b);
    for (int i = 0; i < 10; i++) bleCts[i] = b[i];
    bleGotTime = true;
  } else if (err->status != BLE_HS_EDONE) {
    Serial.printf("ble: time read failed, status %d\n", err->status);
    bleFailed = true;
  }
  return 0;
}

static int bleOnChr(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *) {
  if (err->status == 0 && chr) { ble_gattc_read(conn, chr->val_handle, bleOnRead, nullptr); return BLE_HS_EDONE; }
  // A match ends the search above, so getting here means it was not found or the search failed.
  Serial.printf("ble: no time characteristic, status %d\n", err->status);
  bleFailed = true;
  return 0;
}

static int bleOnSvc(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *) {
  if (err->status == 0 && svc) { bleSvcStart = svc->start_handle; bleSvcEnd = svc->end_handle; }
  else if (err->status == BLE_HS_EDONE) {
    Serial.printf("ble: time service %s\n", bleSvcEnd ? "found" : "NOT found");
    if (bleSvcEnd) ble_gattc_disc_chrs_by_uuid(conn, bleSvcStart, bleSvcEnd, &CTS_CUR.u, bleOnChr, nullptr);
    else bleFailed = true;                       // phone does not offer the time service
  } else {
    Serial.printf("ble: service search failed, status %d\n", err->status);
    bleFailed = true;
  }
  return 0;
}

// Ask the phone for its time over an encrypted connection.
static void bleReadTime(uint16_t conn) {
  bleStatus = "Paired, reading time...";
  bleNeedRedraw = true;
  bleSvcStart = bleSvcEnd = 0;
  int rc = ble_gattc_disc_svc_by_uuid(conn, &CTS_SVC.u, bleOnSvc, nullptr);
  Serial.printf("ble: reading phone time, rc %d\n", rc);
  if (rc != 0) bleFailed = true;
}

class BleCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo& ci) override {
    Serial.println("ble: phone connected");
    bleStatus = "Phone connected, pairing...";
    bleNeedRedraw = true;
    NimBLEDevice::startSecurity(ci.getConnHandle());     // makes the iPhone show its pairing prompt
  }
  void onAuthenticationComplete(NimBLEConnInfo& ci) override {
    Serial.printf("ble: pairing done, encrypted=%d\n", ci.isEncrypted());
    if (!ci.isEncrypted()) { bleStatus = "Pairing failed"; bleNeedRedraw = true; return; }
    bleReadTime(ci.getConnHandle());
  }
  void onDisconnect(NimBLEServer*, NimBLEConnInfo&, int reason) override {
    Serial.printf("ble: disconnected, reason %d\n", reason);
    if (bleAdvertising && millis() < bleUntil) NimBLEDevice::getAdvertising()->start();
  }
} bleCallbacks;

void startBlePairing() {
  if (!bleStarted) {
    NimBLEDevice::init("CrowPanel Clock");
    NimBLEDevice::setSecurityAuth(true, false, true);          // bond, no passkey, secure connections
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
    NimBLEServer* srv = NimBLEDevice::createServer();
    srv->setCallbacks(&bleCallbacks);
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    // iPhone Settings > Bluetooth hides most BLE gadgets, but lists ones that ask for its
    // notification service (ANCS 7905F431-...). We only use that as a "show me" signal; the
    // clock never reads notifications. It fills most of the packet, so the name goes in the
    // scan response.
    static const uint8_t ANCS_SOLICIT[18] = { 17, 0x15,
      0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4, 0x99, 0x4E, 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79 };
    NimBLEAdvertisementData ad, scan;
    bool ok = ad.setFlags(BLE_HS_ADV_F_DISC_GEN) && ad.addData(ANCS_SOLICIT, sizeof ANCS_SOLICIT);
    ok = scan.setName("CrowPanel Clock") && ok;
    ok = adv->setAdvertisementData(ad) && ok;
    ok = adv->setScanResponseData(scan) && ok;
    Serial.printf("ble: advert data %s\n", ok ? "ok" : "FAILED");
    bleStarted = true;
  }
  // The iPhone stays connected after pairing, so there may be no new connection to wait for.
  NimBLEServer* server = NimBLEDevice::getServer();
  if (server->getConnectedCount() > 0) {
    NimBLEConnInfo ci = server->getPeerInfo((uint8_t)0);
    Serial.printf("ble: phone already connected, encrypted=%d\n", ci.isEncrypted());
    if (ci.isEncrypted()) bleReadTime(ci.getConnHandle());
    else { bleStatus = "Phone connected, pairing..."; NimBLEDevice::startSecurity(ci.getConnHandle()); }
    return;
  }
  if (!NimBLEDevice::getAdvertising()->start()) {
    bleStatus = "Bluetooth did not start";
    Serial.println("ble: advertising FAILED to start");
    return;
  }
  bleAdvertising = true;
  bleUntil = millis() + BLE_WINDOW_MS;
  bleStatus = "Waiting for phone (2 min)";
  Serial.println("ble: advertising as CrowPanel Clock");
}

void stopBle() {
  if (bleAdvertising) NimBLEDevice::getAdvertising()->stop();
  bleAdvertising = false;
}

// Runs from loop(): apply a time the phone gave us, and close the pairing window.
void bleLoop() {
  if (bleGotTime) {
    bleGotTime = false;
    uint8_t b[10]; for (int i = 0; i < 10; i++) b[i] = bleCts[i];
    struct tm t = {};
    t.tm_year = (b[0] | (b[1] << 8)) - 1900; t.tm_mon = b[2] - 1; t.tm_mday = b[3];
    t.tm_hour = b[4]; t.tm_min = b[5]; t.tm_sec = b[6]; t.tm_isdst = -1;
    struct timeval tv = { mktime(&t), 0 };                // phone sends its local time
    settimeofday(&tv, NULL);
    char s[40]; strftime(s, sizeof s, "Phone time %b %d, %I:%M %p", &t);
    bleStatus = s;
    Serial.printf("ble: %s\n", s);
    bleNeedRedraw = true;
    stopBle();
  } else if (bleFailed) {
    bleFailed = false;
    bleStatus = "Phone has no time service";
    bleNeedRedraw = true;
  } else if (bleAdvertising && (int32_t)(millis() - bleUntil) >= 0) {
    stopBle();
    bleStatus = "Timed out";
    bleNeedRedraw = true;
  }
}

// ---------- clock options screen ----------
const int O1_Y = 92, O2_Y = 150, O3_Y = 208, O5_Y = 266, O6_Y = 324, O_H = 52, O4_Y = 382, O4_H = 80;
const char* SYNC_TEXT = nullptr;   // shown while a sync is running

String lastSyncText() {
  if (manualTime) return "Set by hand. Tap to return to internet time";
  if (!lastSyncT) return WiFi.status() == WL_CONNECTED ? "Waiting for time server" : "Not synced (no Wi-Fi)";
  struct tm t; time_t v = lastSyncT; localtime_r(&v, &t);
  char b[40]; strftime(b, sizeof b, "Last synced %b %d, %I:%M %p", &t);
  return b;
}

void drawSyncRow(const String& msg, uint16_t color) {
  tft.fillRoundRect(ROW_X, O4_Y, ROW_W, O4_H, 12, 0x2124);
  useFont(tft, 3);
  tft.setTextDatum(middle_left);
  tft.setTextColor(TFT_WHITE);
  tft.drawString("Sync time now", 90, O4_Y + 26);
  useFont(tft, 2);
  tft.setTextColor(color);
  tft.drawString(msg, 90, O4_Y + 58);
  useFont(tft, 3);
  tft.setTextDatum(middle_right);
  tft.setTextColor(0x8410);
  tft.drawString(">", 712, O4_Y + O4_H / 2);
}

void drawOptions() {
  tft.fillScreen(0x10A2);
  drawBackButton();
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  useFont(tft, 5);
  tft.drawString("Clock options", 400, 50);
  drawRow(O1_Y, O_H, "Second hand", sweep ? "Sweeping" : "Ticking", false);
  drawRow(O2_Y, O_H, "Time format", use24h ? "24-hour" : "12-hour", false);
  drawRow(O3_Y, O_H, "Time zone", "Eastern (EST/EDT)", false);
  drawRow(O5_Y, O_H, "Set time", manualTime ? "Manual" : "", true);
  drawRow(O6_Y, O_H, "Phone time", bleStatus.length() ? bleStatus : String("Bluetooth"), true);
  drawSyncRow(lastSyncText(), 0x8410);
}

// Ask the time servers again (reconnecting Wi-Fi if needed) and wait up to 15 s.
void syncNow() {
  drawSyncRow("Syncing...", TFT_CYAN);
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.disconnect();
    delay(200);
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
    uint32_t s0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - s0 < 10000) delay(200);
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("sync now: wifi not connected");
    drawSyncRow("Wi-Fi not connected. Check Settings > Wi-Fi.", TFT_ORANGE);
    return;
  }
  timeSynced = false;
  manualTime = false;
  configTzTime(TZ_INFO, "pool.ntp.org", "time.nist.gov", "time.google.com");   // restarts SNTP
  uint32_t s0 = millis();
  while (!timeSynced && millis() - s0 < 15000) delay(100);
  Serial.printf("sync now: %s\n", timeSynced ? "ok" : "no answer");
  if (timeSynced) drawSyncRow(lastSyncText(), TFT_GREEN);
  else            drawSyncRow("Time server did not answer", TFT_ORANGE);
}

void optionsPress(int x, int y) {
  if (inBack(x, y)) { screen = SCREEN_SETTINGS; drawSettings(); return; }
  if (inRect(x, y, ROW_X, O1_Y, ROW_W, O_H)) {
    sweep = !sweep; prefs.putBool("sweep", sweep);
    drawRow(O1_Y, O_H, "Second hand", sweep ? "Sweeping" : "Ticking", false);
  } else if (inRect(x, y, ROW_X, O2_Y, ROW_W, O_H)) {
    use24h = !use24h; prefs.putBool("h24", use24h);
    drawRow(O2_Y, O_H, "Time format", use24h ? "24-hour" : "12-hour", false);
  } else if (inRect(x, y, ROW_X, O5_Y, ROW_W, O_H)) {
    openTimePicker();
  } else if (inRect(x, y, ROW_X, O6_Y, ROW_W, O_H)) {
    startBlePairing();
    drawOptions();
  } else if (inRect(x, y, ROW_X, O4_Y, ROW_W, O4_H)) {
    syncNow();
  }
}

void setBrightnessFromX(int x) {
  int pct = 10 + (constrain(x, SL_X0, SL_X1) - SL_X0) * 90 / (SL_X1 - SL_X0);
  pct = (pct + 2) / 5 * 5;                 // steps of 5%
  pct = constrain(pct, 10, 100);
  if (pct != brightnessPct) {
    brightnessPct = pct;
    applyBrightness();
    drawBrightnessRow();
  }
}

// ---------- date picker screen ----------
const int COL_X[3] = {200, 400, 600};     // Month, Day, Year column centers
const int COL_W = 180;
const int UP_Y = 118, ARROW_H = 66, VAL_Y = 250, DOWN_Y = 316;
const int CANCEL_X = 160, SAVE_X = 440, BTN_Y = 402, BTN_W = 200, BTN_H = 62;
const int MIN_YEAR = 1950, MAX_YEAR = 2100;

void drawPickerValue(int col) {
  tft.fillRect(COL_X[col] - COL_W / 2, VAL_Y - 36, COL_W, 72, TFT_BLACK);
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  useFont(tft, col == 0 ? 3 : 5);
  String v = col == 0 ? String(MONTHS[pickM - 1]) : col == 1 ? String(pickD) : String(pickY);
  tft.drawString(v, COL_X[col], VAL_Y);
}

void drawArrow(int cx, int y, bool up) {
  tft.fillRoundRect(cx - COL_W / 2, y, COL_W, ARROW_H, 12, 0x2124);
  int my = y + ARROW_H / 2;
  if (up) tft.fillTriangle(cx - 22, my + 12, cx + 22, my + 12, cx, my - 14, TFT_CYAN);
  else    tft.fillTriangle(cx - 22, my - 12, cx + 22, my - 12, cx, my + 14, TFT_CYAN);
}

void drawDatePicker() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  useFont(tft, 4);
  tft.drawString(pickingStart ? "Date Started" : "Retirement Target Date", 400, 40);
  const char* labels[] = {"Month", "Day", "Year"};
  useFont(tft, 2);
  tft.setTextColor(0x8410);
  for (int c = 0; c < 3; c++) {
    tft.drawString(labels[c], COL_X[c], 96);
    drawArrow(COL_X[c], UP_Y, true);
    drawArrow(COL_X[c], DOWN_Y, false);
    drawPickerValue(c);
    useFont(tft, 2);
    tft.setTextColor(0x8410);
  }
  tft.fillRoundRect(CANCEL_X, BTN_Y, BTN_W, BTN_H, 12, 0x4208);
  tft.fillRoundRect(SAVE_X, BTN_Y, BTN_W, BTN_H, 12, 0x03E0);
  useFont(tft, 3);
  tft.setTextColor(TFT_WHITE);
  tft.drawString("Cancel", CANCEL_X + BTN_W / 2, BTN_Y + BTN_H / 2);
  tft.drawString("Save", SAVE_X + BTN_W / 2, BTN_Y + BTN_H / 2);
}

void openDatePicker(bool forStart) {
  pickingStart = forStart;
  if (forStart && startY) { pickY = startY; pickM = startM; pickD = startD; }
  else if (!forStart && retY) { pickY = retY; pickM = retM; pickD = retD; }
  else {                                   // start from today
    time_t n = time(nullptr); struct tm t; localtime_r(&n, &t);
    pickY = t.tm_year + 1900; pickM = t.tm_mon + 1; pickD = t.tm_mday;
  }
  screen = SCREEN_DATE;
  drawDatePicker();
}

// btn: 0-2 = up for Month/Day/Year, 3-5 = down. Returns -1 if none.
int pickerArrowAt(int x, int y) {
  for (int c = 0; c < 3; c++) {
    int bx = COL_X[c] - COL_W / 2;
    if (inRect(x, y, bx, UP_Y, COL_W, ARROW_H, 8)) return c;
    if (inRect(x, y, bx, DOWN_Y, COL_W, ARROW_H, 8)) return c + 3;
  }
  return -1;
}

void pickerStep(int btn) {
  int col = btn % 3, dir = btn < 3 ? 1 : -1;
  if (col == 0) pickM = (pickM - 1 + dir + 12) % 12 + 1;
  else if (col == 1) { int dm = daysIn(pickM, pickY); pickD = (pickD - 1 + dir + dm) % dm + 1; }
  else pickY = constrain(pickY + dir, MIN_YEAR, MAX_YEAR);
  drawPickerValue(col);
  int dm = daysIn(pickM, pickY);             // keep the day valid (e.g. Feb 30 -> Feb 28)
  if (pickD > dm) { pickD = dm; drawPickerValue(1); }
}

// ---------- set time picker screen ----------
// Hour / Minute (/ AM-PM in 12-hour mode). Seconds restart at 0 on Save; the date is kept.
int timeCols() { return use24h ? 2 : 3; }
int timeColX(int c) { return timeCols() == 2 ? (c == 0 ? 280 : 520) : COL_X[c]; }

String timeColText(int col) {
  if (col == 0) return String(use24h ? tpH : (tpH % 12 == 0 ? 12 : tpH % 12));
  if (col == 1) { char b[4]; snprintf(b, sizeof b, "%02d", tpM); return b; }
  return tpH < 12 ? "AM" : "PM";
}

void drawTimeValue(int col) {
  int cx = timeColX(col);
  tft.fillRect(cx - COL_W / 2, VAL_Y - 36, COL_W, 72, TFT_BLACK);
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  useFont(tft, 5);
  tft.drawString(timeColText(col), cx, VAL_Y);
}

void drawTimePicker() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  useFont(tft, 4);
  tft.drawString("Set Time", 400, 40);
  const char* labels[] = {"Hour", "Minute", "AM / PM"};
  for (int c = 0; c < timeCols(); c++) {
    useFont(tft, 2);
    tft.setTextColor(0x8410);
    tft.setTextDatum(middle_center);
    tft.drawString(labels[c], timeColX(c), 96);
    drawArrow(timeColX(c), UP_Y, true);
    drawArrow(timeColX(c), DOWN_Y, false);
    drawTimeValue(c);
  }
  tft.fillRoundRect(CANCEL_X, BTN_Y, BTN_W, BTN_H, 12, 0x4208);
  tft.fillRoundRect(SAVE_X, BTN_Y, BTN_W, BTN_H, 12, 0x03E0);
  useFont(tft, 3);
  tft.setTextColor(TFT_WHITE);
  tft.setTextDatum(middle_center);
  tft.drawString("Cancel", CANCEL_X + BTN_W / 2, BTN_Y + BTN_H / 2);
  tft.drawString("Save", SAVE_X + BTN_W / 2, BTN_Y + BTN_H / 2);
}

void openTimePicker() {
  time_t n = time(nullptr); struct tm t; localtime_r(&n, &t);   // start from the current time
  tpH = t.tm_hour; tpM = t.tm_min;
  screen = SCREEN_TIME;
  drawTimePicker();
}

// btn: 0-2 = up for column 0-2, 3-5 = down. Returns -1 if none.
int timeArrowAt(int x, int y) {
  for (int c = 0; c < timeCols(); c++) {
    int bx = timeColX(c) - COL_W / 2;
    if (inRect(x, y, bx, UP_Y, COL_W, ARROW_H, 8)) return c;
    if (inRect(x, y, bx, DOWN_Y, COL_W, ARROW_H, 8)) return c + 3;
  }
  return -1;
}

void timeStep(int btn) {
  int col = btn % 3, dir = btn < 3 ? 1 : -1;
  if (col == 0) {
    if (use24h) tpH = (tpH + dir + 24) % 24;
    else tpH = (tpH / 12) * 12 + ((tpH % 12) + dir + 12) % 12;   // stay in AM or PM
  } else if (col == 1) tpM = (tpM + dir + 60) % 60;
  else tpH = (tpH + 12) % 24;                                      // AM <-> PM
  drawTimeValue(col);
}

void saveManualTime() {
  time_t n = time(nullptr); struct tm t; localtime_r(&n, &t);
  t.tm_hour = tpH; t.tm_min = tpM; t.tm_sec = 0; t.tm_isdst = -1;
  struct timeval tv = { mktime(&t), 0 };
  settimeofday(&tv, NULL);
  esp_sntp_stop();            // otherwise the next internet sync would undo it
  manualTime = true;
  Serial.printf("time set by hand: %02d:%02d\n", tpH, tpM);
}

// ---------- retirement screens ----------
// Local-noon timestamp for a date, so day differences aren't thrown off by DST.
time_t dateAt(int y, int m, int d) {
  struct tm tm = {};
  tm.tm_year = y - 1900; tm.tm_mon = m - 1; tm.tm_mday = d; tm.tm_hour = 12; tm.tm_isdst = -1;
  return mktime(&tm);
}

void drawNotSet(const char* msg = nullptr) {
  canvas.setTextDatum(middle_center);
  canvas.loadFont(FONT_MEDIUM);
  outlinedString(msg ? msg : "Set your Target Date in Settings", 400, 220, 0xC618);
  canvas.unloadFont();
}

void drawCountdown(const struct tm &t) {
  if (!retY) { drawNotSet(); return; }
  long days = daysToRetirement();
  Serial.printf("countdown: %ld days\n", days);

  canvas.setTextDatum(middle_center);
  canvas.loadFont(FONT_MEDIUM);
  outlinedString(days == 0 ? "Retirement day!" : "Days until retirement", 400, 58, TFT_WHITE);
  outlinedString(retirementText(), 400, 352, 0xC618);

  canvas.setTextDatum(baseline_center);
  canvas.loadFont(FONT_TIME);                  // large smooth digits
  outlinedString(String(days), 400, 280, TFT_CYAN, 3);

  // progress bar under the date, with "% complete" written in the middle
  time_t start = startY ? dateAt(startY, startM, startD) : 0;
  time_t end = dateAt(retY, retM, retD);
  if (startY && end > start) {
    double frac = constrain(difftime(time(nullptr), start) / difftime(end, start), 0.0, 1.0);
    const int BX = 100, BY = 392, BW = 600, BH = 48;
    canvas.fillRoundRect(BX - 3, BY - 3, BW + 6, BH + 6, BH / 2 + 3, TFT_BLACK);
    canvas.fillRoundRect(BX, BY, BW, BH, BH / 2, 0x2124);
    int fw = (int)(BW * frac);
    if (fw > BH) canvas.fillRoundRect(BX, BY, fw, BH, BH / 2, 0x0480);   // darker green so the text reads
    char pct[24];
    snprintf(pct, sizeof pct, "%.1f%% complete", frac * 100.0);
    canvas.setTextDatum(middle_center);
    canvas.loadFont(FONT_SMALL);
    outlinedString(pct, 400, BY + BH / 2, TFT_WHITE);
  }
  canvas.unloadFont();
}

void drawPercent(const struct tm &t) {
  if (!retY || !startY) { drawNotSet(!startY && retY ? "Set your Date started in Settings" : nullptr); return; }
  time_t end = dateAt(retY, retM, retD);
  time_t start = dateAt(startY, startM, startD);
  if (end <= start) { drawNotSet("Date started must be before Target Date"); return; }
  double totalYears = difftime(end, start) / (365.2425 * 86400.0);
  time_t now = time(nullptr);
  double frac = difftime(now, start) / difftime(end, start);
  frac = constrain(frac, 0.0, 1.0);
  double yearsDone = frac * totalYears;
  Serial.printf("progress: %.2f%%, %.2f of %.2f years\n", frac * 100, yearsDone, totalYears);

  canvas.setTextDatum(middle_center);
  canvas.loadFont(FONT_MEDIUM);
  outlinedString("Career complete", 400, 60, TFT_WHITE);

  // big number: whole part and tenths in the large digit font, a drawn decimal
  // point, and "%" from the medium font (the large font has digits only)
  char whole[8], tenth[4];
  int tenths = (int)lround(frac * 1000.0);
  snprintf(whole, sizeof whole, "%d", tenths / 10);
  snprintf(tenth, sizeof tenth, "%d", tenths % 10);
  const int BASE = 262, DOT_W = 44;
  canvas.loadFont(FONT_TIME);
  int w1 = canvas.textWidth(whole), w2 = canvas.textWidth(tenth);
  canvas.loadFont(FONT_MEDIUM);
  canvas.setTextSize(1.6f);
  int pw = canvas.textWidth("%");
  int x0 = 400 - (w1 + DOT_W + w2 + 8 + pw) / 2;
  canvas.setTextDatum(baseline_left);
  outlinedString("%", x0 + w1 + DOT_W + w2 + 8, BASE, TFT_GREEN, 3);
  canvas.setTextSize(1);
  canvas.loadFont(FONT_TIME);
  outlinedString(whole, x0, BASE, TFT_GREEN, 3);
  outlinedString(tenth, x0 + w1 + DOT_W, BASE, TFT_GREEN, 3);
  canvas.fillSmoothCircle(x0 + w1 + DOT_W / 2, BASE - 12, 15, TFT_BLACK);
  canvas.fillSmoothCircle(x0 + w1 + DOT_W / 2, BASE - 12, 12, TFT_GREEN);
  canvas.unloadFont();

  // progress bar
  const int BX = 100, BY = 300, BW = 600, BH = 34;
  canvas.fillRoundRect(BX - 3, BY - 3, BW + 6, BH + 6, BH / 2 + 3, TFT_BLACK);
  canvas.fillRoundRect(BX, BY, BW, BH, BH / 2, 0x2124);
  int fw = (int)(BW * frac);
  if (fw > BH) canvas.fillRoundRect(BX, BY, fw, BH, BH / 2, TFT_GREEN);

  char yrs[40];
  snprintf(yrs, sizeof yrs, "%.1f of %.1f years", yearsDone, totalYears);
  canvas.setTextDatum(middle_center);
  canvas.loadFont(FONT_MEDIUM);
  outlinedString(yrs, 400, 385, 0xC618);
  canvas.unloadFont();
}

// ---------- Wi-Fi screen ----------
const int SCAN_X = 60, SCAN_Y = 180, SCAN_W = 680, SCAN_H = 54;
const int NET_Y = 248, NET_H = 44, NET_GAP = 2, MAX_NETS = 5;
String netSsid[MAX_NETS];
int netRssi[MAX_NETS];
bool netOpen[MAX_NETS];
int netCount = 0;
String kbSsid, kbText;           // network being joined, password being typed
bool kbNumbers = false, kbShift = false;

void drawSignal(int x, int y, int rssi, uint16_t on, uint16_t off) {   // 4 bars, bottom-left at x,y
  int lvl = rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : 1;
  for (int i = 0; i < 4; i++)
    tft.fillRect(x + i * 8, y - 6 - i * 5, 6, 6 + i * 5, i < lvl ? on : off);
}

void drawBackButton() {
  tft.fillRoundRect(BACK_X, BACK_Y, BACK_W, BACK_H, 12, 0x4208);
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  useFont(tft, 3);
  tft.drawString("< Back", BACK_X + BACK_W / 2, BACK_Y + BACK_H / 2);
}

void drawWifiStatus() {
  tft.fillRoundRect(60, 96, 680, 72, 12, 0x2124);
  tft.setTextDatum(middle_left);
  useFont(tft, 3);
  if (WiFi.status() == WL_CONNECTED) {
    tft.setTextColor(TFT_WHITE);
    tft.drawString("Connected: " + WiFi.SSID(), 84, 118);
    useFont(tft, 2);
    tft.setTextColor(0x8410);
    tft.drawString("IP " + WiFi.localIP().toString() + "   signal " + String(WiFi.RSSI()) + " dBm", 84, 150);
    drawSignal(684, 142, WiFi.RSSI(), TFT_CYAN, 0x4208);
  } else {
    tft.setTextColor(TFT_ORANGE);
    tft.drawString("Not connected", 84, 118);
    useFont(tft, 2);
    tft.setTextColor(0x8410);
    tft.drawString("Saved network: " + wifiSsid, 84, 150);
  }
}

void drawNetList(const char* msg = nullptr) {
  tft.fillRect(0, NET_Y, 800, 480 - NET_Y, 0x10A2);
  useFont(tft, 3);
  if (msg) {
    tft.setTextDatum(middle_center);
    tft.setTextColor(0x8410);
    tft.drawString(msg, 400, NET_Y + 60);
    return;
  }
  for (int i = 0; i < netCount; i++) {
    int y = NET_Y + i * (NET_H + NET_GAP);
    bool current = WiFi.status() == WL_CONNECTED && netSsid[i] == WiFi.SSID();
    tft.fillRoundRect(60, y, 680, NET_H, 8, current ? 0x0210 : 0x2124);
    tft.setTextDatum(middle_left);
    tft.setTextColor(TFT_WHITE);
    tft.drawString(netSsid[i], 84, y + NET_H / 2);
    tft.setTextDatum(middle_right);
    useFont(tft, 2);
    tft.setTextColor(0x8410);
    tft.drawString(netOpen[i] ? "open" : "locked", 660, y + NET_H / 2);
    useFont(tft, 3);
    drawSignal(674, y + NET_H - 8, netRssi[i], TFT_CYAN, 0x4208);
  }
}

void scanNetworks() {
  drawNetList("Scanning...");
  // The radio refuses to scan while it is busy retrying a network it can't reach (for example
  // after a router change), so pause the retries during the scan.
  bool retrying = WiFi.status() != WL_CONNECTED;
  if (retrying) {
    WiFi.setAutoReconnect(false);
    WiFi.disconnect();
    delay(200);
  }
  int n = WiFi.scanNetworks();                // takes a few seconds
  netCount = 0;
  for (int i = 0; i < n && netCount < MAX_NETS; i++) {   // results come strongest first
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;            // hidden network
    bool dup = false;
    for (int j = 0; j < netCount; j++) if (netSsid[j] == s) dup = true;
    if (dup) continue;
    netSsid[netCount] = s;
    netRssi[netCount] = WiFi.RSSI(i);
    netOpen[netCount] = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
    netCount++;
  }
  WiFi.scanDelete();
  if (retrying) {                             // go back to trying the saved network
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  }
  Serial.printf("wifi scan: result %d, %d networks listed\n", n, netCount);
  drawNetList(netCount ? nullptr : n < 0 ? "Scan failed. Tap Scan to try again." : "No networks found");
}

void drawWifiScreen() {
  tft.fillScreen(0x10A2);
  drawBackButton();
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  useFont(tft, 5);
  tft.drawString("Wi-Fi", 400, 50);
  drawWifiStatus();
  tft.fillRoundRect(SCAN_X, SCAN_Y, SCAN_W, SCAN_H, 12, 0x4208);
  tft.setTextDatum(middle_center);
  useFont(tft, 3);
  tft.setTextColor(TFT_CYAN);
  tft.drawString("Scan for networks", 400, SCAN_Y + SCAN_H / 2);
  drawNetList(netCount ? nullptr : " ");
}

void openWifiScreen() {
  screen = SCREEN_WIFI;
  drawWifiScreen();
  if (netCount == 0) scanNetworks();
}

// Try a network; keep it only if it connects. Otherwise go back to the saved one.
void connectTo(const String& ssid, const String& pass) {
  tft.fillScreen(0x10A2);
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  useFont(tft, 3);
  tft.drawString("Connecting to " + ssid + " ...", 400, 220);

  WiFi.disconnect();
  delay(200);
  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) delay(200);

  if (WiFi.status() == WL_CONNECTED) {
    wifiSsid = ssid; wifiPass = pass;
    prefs.putString("ssid", wifiSsid);
    prefs.putString("pass", wifiPass);
    Serial.printf("wifi: connected to %s, saved\n", ssid.c_str());
    tft.setTextColor(TFT_GREEN);
    tft.drawString("Connected!", 400, 280);
  } else {
    Serial.printf("wifi: could not connect to %s\n", ssid.c_str());
    tft.setTextColor(TFT_ORANGE);
    tft.drawString("Couldn't connect. Check the password.", 400, 280);
    WiFi.disconnect();
    delay(200);
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());   // back to the saved network
  }
  delay(1800);
  screen = SCREEN_WIFI;
  drawWifiScreen();
}

// ---------- on-screen keyboard ----------
// '\x01' = shift / symbols-more, '\b' = backspace
const char* KB_LETTERS[3] = {"qwertyuiop", "asdfghjkl", "\x01zxcvbnm\b"};
const char* KB_NUMBERS[3] = {"1234567890", "-/:;()$&@\"", "\x01.,?!'#%\b"};
const char* KB_MORE[3]    = {"[]{}^*+=_\\", "|~<>`", "\x01.,?!'#%\b"};
bool kbMore = false;
const int KB_Y0 = 160, KB_KH = 60, KB_GAP = 8, KB_KW = 70, KB_STEP = 78;
const int KB_ROW4_Y = KB_Y0 + 3 * (KB_KH + KB_GAP);
const int KB_FIELD_Y = 82, KB_FIELD_H = 58;
// row 4: [ABC/123] [space] [Connect]
const int K4_MODE_X = 11, K4_MODE_W = 140, K4_SPACE_X = 159, K4_SPACE_W = 380, K4_OK_X = 547, K4_OK_W = 242;

const char* kbRow(int r) { return kbNumbers ? (kbMore ? KB_MORE[r] : KB_NUMBERS[r]) : KB_LETTERS[r]; }
int kbRowX0(int r) { return (800 - (int)strlen(kbRow(r)) * KB_STEP + KB_GAP) / 2; }

void drawKbField() {
  tft.fillRoundRect(40, KB_FIELD_Y, 720, KB_FIELD_H, 10, TFT_WHITE);
  tft.setTextDatum(middle_left);
  useFont(tft, 3);
  tft.setTextColor(TFT_BLACK);
  String shown = kbText;
  while (shown.length() > 36) shown.remove(0, 1);   // keep the end visible
  tft.drawString(shown + "_", 56, KB_FIELD_Y + KB_FIELD_H / 2);
}

void drawKey(int x, int y, int w, const String& label, uint16_t bg) {
  tft.fillRoundRect(x, y, w, KB_KH, 8, bg);
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  tft.drawString(label, x + w / 2, y + KB_KH / 2);
}

void drawKeys() {
  tft.fillRect(0, KB_Y0 - 4, 800, 480 - KB_Y0 + 4, 0x10A2);
  useFont(tft, 3);
  for (int r = 0; r < 3; r++) {
    const char* row = kbRow(r);
    int x0 = kbRowX0(r), y = KB_Y0 + r * (KB_KH + KB_GAP);
    for (int i = 0; row[i]; i++) {
      char c = row[i];
      String label;
      uint16_t bg = 0x4208;
      if (c == '\x01') { label = kbNumbers ? (kbMore ? "123" : "#+=") : "^"; bg = kbShift && !kbNumbers ? 0x03EF : 0x2945; }
      else if (c == '\b') { label = "<x"; bg = 0x2945; }
      else label = String((char)(kbShift && !kbNumbers ? toupper(c) : c));
      drawKey(x0 + i * KB_STEP, y, KB_KW, label, bg);
    }
  }
  drawKey(K4_MODE_X, KB_ROW4_Y, K4_MODE_W, kbNumbers ? "ABC" : "123", 0x2945);
  drawKey(K4_SPACE_X, KB_ROW4_Y, K4_SPACE_W, "space", 0x4208);
  drawKey(K4_OK_X, KB_ROW4_Y, K4_OK_W, "Connect", 0x03E0);
}

void openKeyboard(const String& ssid) {
  screen = SCREEN_KEYBOARD;
  kbSsid = ssid;
  kbText = "";
  kbNumbers = kbShift = kbMore = false;
  tft.fillScreen(0x10A2);
  tft.fillRoundRect(20, 12, 130, 56, 12, 0x4208);
  tft.setTextDatum(middle_center);
  tft.setTextColor(TFT_WHITE);
  useFont(tft, 3);
  tft.drawString("Cancel", 85, 40);
  tft.setTextDatum(middle_left);
  tft.drawString("Password for " + ssid, 170, 40);
  drawKbField();
  drawKeys();
}

void keyboardPress(int x, int y) {
  if (inRect(x, y, 20, 12, 130, 56, 8)) { screen = SCREEN_WIFI; drawWifiScreen(); return; }
  if (y >= KB_ROW4_Y - KB_GAP / 2) {
    if (x < K4_SPACE_X - KB_GAP / 2) { kbNumbers = !kbNumbers; kbMore = false; kbShift = false; drawKeys(); }
    else if (x < K4_OK_X - KB_GAP / 2) { if (kbText.length() < 63) { kbText += ' '; drawKbField(); } }
    else connectTo(kbSsid, kbText);
    return;
  }
  for (int r = 0; r < 3; r++) {
    int ky = KB_Y0 + r * (KB_KH + KB_GAP);
    if (y < ky - KB_GAP / 2 || y >= ky + KB_KH + KB_GAP / 2) continue;
    const char* row = kbRow(r);
    int i = (x - kbRowX0(r) + KB_GAP / 2) / KB_STEP;
    if (x < kbRowX0(r) - KB_GAP / 2 || i < 0 || i >= (int)strlen(row)) return;
    char c = row[i];
    if (c == '\x01') {
      if (kbNumbers) kbMore = !kbMore; else kbShift = !kbShift;
      drawKeys();
    } else if (c == '\b') {
      if (kbText.length()) { kbText.remove(kbText.length() - 1); drawKbField(); }
    } else if (kbText.length() < 63) {
      kbText += (char)(kbShift && !kbNumbers ? toupper(c) : c);
      drawKbField();
      if (kbShift) { kbShift = false; drawKeys(); }   // shift applies to one letter
    }
    return;
  }
}

void wifiScreenPress(int x, int y) {
  if (inBack(x, y)) { screen = SCREEN_SETTINGS; drawSettings(); return; }
  if (inRect(x, y, SCAN_X, SCAN_Y, SCAN_W, SCAN_H, 4)) { scanNetworks(); return; }
  for (int i = 0; i < netCount; i++) {
    int ny = NET_Y + i * (NET_H + NET_GAP);
    if (inRect(x, y, 60, ny, 680, NET_H)) {
      if (netOpen[i]) connectTo(netSsid[i], "");
      else openKeyboard(netSsid[i]);
      return;
    }
  }
}

// ---------- touch handling ----------
bool draggingSlider = false;
int holdBtn = -1;
uint32_t nextRepeat = 0;

void goToClock() {
  screen = SCREEN_CLOCK;
  needRedraw = true;
}

void handlePress(int x, int y) {
  if (screen == SCREEN_CLOCK) {
    if (inGear(x, y)) { screen = SCREEN_SETTINGS; drawSettings(); }
    else if (inRefresh(x, y)) {
      drawRefresh(tft, REFRESH_X, REFRESH_Y, REFRESH_R, TFT_CYAN);   // lit while the photo loads
      loadRandomPhoto();
      needRedraw = true;
    }
    else { view = (view + 1) % VIEW_COUNT; needRedraw = true; }
  } else if (screen == SCREEN_SETTINGS) {
    if (inBack(x, y)) goToClock();
    else if (inRect(x, y, ROW_X, BRI_Y, ROW_W, BRI_H)) { draggingSlider = true; setBrightnessFromX(x); }
    else if (inRect(x, y, ROW_X, RET_Y, ROW_W, RET_H)) openDatePicker(false);
    else if (inRect(x, y, ROW_X, WIFI_Y, ROW_W, WIFI_H)) openWifiScreen();
    else if (inRect(x, y, ROW_X, START_Y, ROW_W, START_H)) openDatePicker(true);
    else if (inRect(x, y, ROW_X, OPT_Y, ROW_W, OPT_H)) { screen = SCREEN_OPTIONS; drawOptions(); }
  } else if (screen == SCREEN_OPTIONS) {
    optionsPress(x, y);
  } else if (screen == SCREEN_TIME) {
    int b = timeArrowAt(x, y);
    if (b >= 0) { timeStep(b); holdBtn = b; nextRepeat = millis() + 450; }
    else if (inRect(x, y, CANCEL_X, BTN_Y, BTN_W, BTN_H, 8)) { screen = SCREEN_OPTIONS; drawOptions(); }
    else if (inRect(x, y, SAVE_X, BTN_Y, BTN_W, BTN_H, 8)) {
      saveManualTime();
      screen = SCREEN_OPTIONS; drawOptions();
    }
  } else if (screen == SCREEN_WIFI) {
    wifiScreenPress(x, y);
  } else if (screen == SCREEN_KEYBOARD) {
    keyboardPress(x, y);
  } else if (screen == SCREEN_DATE) {
    int b = pickerArrowAt(x, y);
    if (b >= 0) { pickerStep(b); holdBtn = b; nextRepeat = millis() + 450; }
    else if (inRect(x, y, CANCEL_X, BTN_Y, BTN_W, BTN_H, 8)) { screen = SCREEN_SETTINGS; drawSettings(); }
    else if (inRect(x, y, SAVE_X, BTN_Y, BTN_W, BTN_H, 8)) {
      if (pickingStart) {
        startY = pickY; startM = pickM; startD = pickD;
        prefs.putUShort("stY", startY); prefs.putUChar("stM", startM); prefs.putUChar("stD", startD);
        Serial.printf("start date saved: %s\n", startText().c_str());
      } else {
        retY = pickY; retM = pickM; retD = pickD;
        prefs.putUShort("retY", retY); prefs.putUChar("retM", retM); prefs.putUChar("retD", retD);
        Serial.printf("retirement date saved: %s\n", retirementText().c_str());
      }
      screen = SCREEN_SETTINGS; drawSettings();
    }
  }
}

void handleHold(int x, int y) {
  if (draggingSlider) setBrightnessFromX(x);
  if (holdBtn >= 0 && (int32_t)(millis() - nextRepeat) >= 0) {   // hold an arrow to scroll
    if (screen == SCREEN_TIME) { if (holdBtn % 3 != 2) timeStep(holdBtn); }   // AM/PM doesn't repeat
    else pickerStep(holdBtn);
    nextRepeat = millis() + 110;
  }
}

void handleRelease() {
  if (draggingSlider) {
    draggingSlider = false;
    prefs.putUChar("bright", brightnessPct);   // save once, on release
    Serial.printf("brightness saved: %d%%\n", brightnessPct);
  }
  holdBtn = -1;
}

// Set the clock from the compile time (__DATE__ "Dec 12 2026", __TIME__ "12:48:03")
void setClockFromBuild() {
  const char* months = "JanFebMarAprMayJunJulAugSepOctNovDec";
  char mon[4] = {0};
  struct tm tm = {};
  sscanf(__DATE__, "%3s %d %d", mon, &tm.tm_mday, &tm.tm_year);
  sscanf(__TIME__, "%d:%d:%d", &tm.tm_hour, &tm.tm_min, &tm.tm_sec);
  tm.tm_mon = (strstr(months, mon) - months) / 3;
  tm.tm_year -= 1900;
  tm.tm_isdst = -1;
  setenv("TZ", TZ_INFO, 1);
  tzset();
  struct timeval now = { mktime(&tm) + 20, 0 };  // ~20 s for upload + boot
  settimeofday(&now, NULL);
}

void setup() {
  Serial.begin(115200);
  uint8_t addr = touchPowerUp();
  touchFound = addr;
  if (addr) {
    auto c = tft.touch()->config();
    c.i2c_addr = addr;
    tft.touch()->config(c);
    Serial.printf("touch chip found at 0x%02X\n", addr);
  } else {
    Serial.println("touch chip NOT found (only the 0x18 expander answers)");
  }

  tft.init();
  loadSettings();
  applyBrightness();
  tft.fillScreen(TFT_BLACK);

  for (LGFX_Sprite* sp : {&canvas, &bg, &dialBg}) {   // three full screens in PSRAM
    sp->setPsram(true);
    sp->setColorDepth(16);
    if (!sp->createSprite(800, 480)) Serial.println("sprite: out of memory");
  }
  bg.fillScreen(TFT_BLACK);
  startSD();
  loadRandomPhoto();

  setClockFromBuild();
  startWifiTime();
}

void loop() {
  int32_t tx, ty;
  bool touched = tft.getTouch(&tx, &ty);
  bool pressed = touched && !wasTouched;
  bool released = !touched && wasTouched;
  wasTouched = touched;
  if (pressed) {
    Serial.printf("tap %d,%d\n", (int)tx, (int)ty);
    handlePress(tx, ty);
  } else if (touched) {
    handleHold(tx, ty);
  }
  if (released) handleRelease();
  bleLoop();
  if (bleNeedRedraw) {
    bleNeedRedraw = false;
    if (screen == SCREEN_OPTIONS) drawOptions();
  }

  static uint32_t lastStatus = 0;
  if (millis() - lastStatus > 10000) {
    lastStatus = millis();
    if (touchFound) Serial.printf("status: touch chip at 0x%02X\n", touchFound);
    else Serial.println("status: touch chip NOT found");
    Serial.printf("status: wifi %s, time %s\n",
      WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "not connected",
      timeSynced ? "synced from internet" : "from compile time");
    time_t n = time(nullptr); char b[32]; strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", localtime(&n));
    Serial.printf("status: clock reads %s\n", b);
    Serial.printf("status: sd %s, %d photos, showing %s\n", sdOk ? "ok" : "missing", (int)photos.size(), photoName.length() ? photoName.c_str() : "none");
  }

  struct timeval tv;
  gettimeofday(&tv, NULL);
  struct tm t;
  localtime_r(&tv.tv_sec, &t);
  bool slowView = view == VIEW_COUNTDOWN || view == VIEW_PERCENT;   // only change slowly
  bool due = slowView ? t.tm_min != lastMin : t.tm_sec != lastSec;
  if (view == VIEW_ANALOG && sweep && millis() - lastFrameMs >= 50) due = true;   // ~20 fps sweep
  if (screen == SCREEN_CLOCK && t.tm_yday != photoDay) {    // midnight: new photo
    loadRandomPhoto();
    needRedraw = true;
  }
  if (screen == SCREEN_CLOCK && (needRedraw || due)) {
    lastSec = t.tm_sec;
    lastMin = t.tm_min;
    needRedraw = false;
    lastFrameMs = millis();
    if (view != VIEW_ANALOG) bg.pushSprite(&canvas, 0, 0);   // start from the photo
    if (view == VIEW_COUNTDOWN) drawCountdown(t);
    else if (view == VIEW_PERCENT) drawPercent(t);
    else if (view == VIEW_DIGITAL) drawDigital(t);
    else drawAnalog(t, tv.tv_usec / 1000000.0f);
    drawGear(GEAR_X, GEAR_Y, GEAR_R, 0xC618);
    drawRefresh(canvas, REFRESH_X, REFRESH_Y, REFRESH_R, 0xC618);
    canvas.pushSprite(&tft, 0, 0);
  }
  delay(view == VIEW_ANALOG && sweep && screen == SCREEN_CLOCK ? 2 : 20);
}
