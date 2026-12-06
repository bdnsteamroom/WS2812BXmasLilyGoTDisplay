/*
  WS2812B strip (144 LEDs) + LilyGo T-Display S3 AMOLED Touch (1.91", 536x240)
  ---------------------------------------------------------------------------
  Touch control panel (landscape, 536x240):

    [Rainbow][Comet][Confetti][Breathe][Solid][Flash]   <- tap to pick effect
    Bright  [=========-----------]                   <- drag
    Colour  [rainbow gradient |W]                    <- drag (W = warm white)
    [ ON/OFF ]  ~1234 mA  60 fps  PROGRAM
                xmas.local  192.168.1.50

  Web interface (block programming):
    Open http://xmas.local/ (or the IP shown on the screen). Drag blocks under
    "when lights start": show <animation>, set colour, set brightness,
    set speed, wait,
    repeat N times / repeat forever, lights off. Run sends the program to the
    lights, saves it in flash and starts it; it starts again after a power cut.
    Tapping an effect or ON/OFF on the screen, or pressing BOOT, stops the
    program and hands control back to the touch screen.
    WiFi: joins the network in secrets.h; if that fails within 30 s it starts
    its own network (AP_SSID / AP_PASS in secrets.h), page at http://192.168.4.1/

  Wiring:
    GPIO1 -> 74AHCT125 1A (pin 2)
    74AHCT125 1OE (pin 1) -> GND, VCC (pin 14) -> 5V, GND (pin 7) -> GND
    1Y (pin 3) -> 330 ohm -> strip DIN
    Strip 5V + GND straight from the 5V 10A supply
    All grounds (supply, strip, 74AHCT125, board) joined together
    Pins used by the board itself, don't wire anything else to them:
      display 5, 6, 7, 17, 18, 38, 47, 48   touch 2, 3, 21

  Physical button:
    BOOT (GPIO0) short press -> next effect
    BOOT (GPIO0) hold 1 s    -> lights on/off
    (The touch version has no second button: GPIO21 is the touch interrupt.)

  Libraries (Arduino Library Manager):
    - FastLED                  (3.7 or newer, for fill_rainbow_circular)
    - GFX Library for Arduino  (Arduino_GFX, drives the RM67162 AMOLED)
    - U8g2                     (fonts)
    - ESP Async WebServer + Async TCP (ESP32Async)
    - ArduinoJson (7.x)
    The touch controller (CST816, I2C 0x15) is read directly with Wire.
    The web page and Blockly 10.4.3 are packed into web_assets.h by
    tools/make_web_assets.py: re-run it after editing web/index.html.

  Board settings:
    Board: "ESP32S3 Dev Module"
    USB CDC On Boot: Enabled
    PSRAM: OPI PSRAM        (the 536x240 screen buffer lives in PSRAM)
    Flash Size: 16MB
    Partition Scheme: 8M with spiffs (3MB APP/1.5MB SPIFFS)   (sketch is ~1.4 MB)
    arduino-cli FQBN:
      esp32:esp32:esp32s3:CDCOnBoot=cdc,FlashSize=16M,PSRAM=opi,PartitionScheme=default_8MB
*/

#include <Wire.h>
#include <FastLED.h>
#include <U8g2lib.h>                 // must come before Arduino_GFX (fonts)
#include <Arduino_GFX_Library.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <ESPAsyncWebServer.h>
#include <AsyncJson.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include "web_assets.h"

// Types first, so the Arduino-generated function prototypes can see them
struct Rect {
  int16_t x, y, w, h;
  bool contains(int16_t px, int16_t py) const {
    return px >= x && px < x + w && py >= y && py < y + h;
  }
};
enum Press { NO_PRESS, SHORT_PRESS, LONG_PRESS };
struct Op { uint8_t code; uint32_t a; };            // one step of a block program
struct LoopFrame { uint16_t start; uint32_t left; }; // left = 0 means forever

// ---------- Hardware ----------
#define PIN_DISPLAY_POWER 38    // switches the AMOLED panel on (touch version)
#define PIN_BTN_MODE       0    // BOOT button

#define TOUCH_SDA       3
#define TOUCH_SCL       2
#define TOUCH_ADDR   0x15

// Touch orientation for gfx->setRotation(1). On this board the CST816T already
// reports landscape coordinates (x 0..535, y 0..239), so no swap or flip is needed.
// If taps land in the wrong place, set TOUCH_DEBUG to 1, watch the
// Serial Monitor while tapping the corners, and flip these.
#define TOUCH_SWAP_XY   0
#define TOUCH_FLIP_X    0
#define TOUCH_FLIP_Y    0
#define TOUCH_DEBUG     0

#define DATA_PIN        1
#define NUM_LEDS      144
#define LED_TYPE   WS2812B
#define COLOR_ORDER    GRB
#define MAX_MILLIAMPS 6000   // strip power budget

#define SCREEN_W 536
#define SCREEN_H 240
#define PANEL_BRIGHTNESS 200 // AMOLED brightness 0-255

// ---------- WiFi ----------
// WIFI_SSID, WIFI_PASS, AP_SSID, AP_PASS live in secrets.h (not in git):
// copy secrets.example.h to secrets.h and fill in your network.
#include "secrets.h"
const char *HOSTNAME  = "xmas";            // http://xmas.local/

CRGB leds[NUM_LEDS];

Arduino_DataBus *bus   = new Arduino_ESP32QSPI(6, 47, 18, 7, 48, 5);  // CS SCK D0 D1 D2 D3
Arduino_GFX     *panel = new Arduino_RM67162(bus, 17, 0);             // reset pin, rotation
Arduino_Canvas  *gfx   = new Arduino_Canvas(240, 536, panel);         // native portrait size

// ---------- State ----------
enum Effect { RAINBOW, COMET, CONFETTI, BREATHE, SOLID, FLASH, NUM_EFFECTS };
const char *effectNames[] = {"Rainbow", "Comet", "Confetti", "Breathe", "Solid", "Flash"};

uint8_t effect     = RAINBOW;
uint8_t brightness = 96;
uint8_t userHue    = 160;     // picked colour (blue)
bool    useWhite   = false;   // warm white chosen on the colour bar
bool    useCustom  = false;   // exact colour set by a "set colour" block
CRGB    customColour = CRGB::Red;
bool    powerOn    = true;
bool    uiDirty    = true;
uint32_t fps       = 0;
uint16_t animSpeed = 100;     // animation speed in %, 100 = normal (set by a program)
extern bool progRunning;      // defined with the block program below

const CRGB WARM_WHITE(255, 147, 41);   // ~2700K

CRGB chosenColour() {
  if (useCustom) return customColour;
  return useWhite ? WARM_WHITE : CRGB(CHSV(userHue, 255, 255));
}

// ---------- UI layout ----------

Rect effectBtn(uint8_t i) { return {int16_t(4 + i * 88), 4, 84, 56}; }
const Rect brightTrack = {110, 72, 414, 44};
const Rect colourTrack = {110, 128, 414, 44};
const int16_t whiteZone = 34;            // last 34 px of colour bar = warm white
const Rect powerBtn    = {4, 184, 140, 52};

// Slightly taller hit areas so sliders are easy to grab
const Rect brightHit = {100, 64, 436, 60};
const Rect colourHit = {100, 120, 436, 60};

// ---------- Touch (CST816) ----------
void touchBegin() {
  Wire.begin(TOUCH_SDA, TOUCH_SCL);
  Wire.setClock(400000);

  // Disable auto-sleep so the controller always answers I2C polls
  Wire.beginTransmission(TOUCH_ADDR);
  Wire.write(0xFE);
  Wire.write(0x01);
  Wire.endTransmission();
}

bool touchRead(int16_t &sx, int16_t &sy) {
  Wire.beginTransmission(TOUCH_ADDR);
  Wire.write(0x02);                       // finger count, then X/Y registers
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(TOUCH_ADDR, 5) != 5) return false;

  uint8_t fingers = Wire.read() & 0x0F;
  uint8_t xh = Wire.read(), xl = Wire.read();
  uint8_t yh = Wire.read(), yl = Wire.read();
  if (fingers == 0) return false;

  int16_t rx = ((xh & 0x0F) << 8) | xl;   // along the long side: 0..535
  int16_t ry = ((yh & 0x0F) << 8) | yl;   // along the short side: 0..239

#if TOUCH_SWAP_XY
  sx = ry; sy = rx;
#else
  sx = rx; sy = ry;
#endif
#if TOUCH_FLIP_X
  sx = (SCREEN_W - 1) - sx;
#endif
#if TOUCH_FLIP_Y
  sy = (SCREEN_H - 1) - sy;
#endif

#if TOUCH_DEBUG
  Serial.printf("raw %d,%d -> screen %d,%d\n", rx, ry, sx, sy);
#endif
  return true;
}

// ---------- BOOT button: short press / long press (active LOW) ----------

Press readModeButton() {
  static bool     down = false, longFired = false;
  static uint32_t downAt = 0, lastChange = 0;
  bool now = digitalRead(PIN_BTN_MODE) == LOW;
  uint32_t t = millis();

  if (now != down && t - lastChange > 30) {          // debounced edge
    lastChange = t;
    down = now;
    if (down) { downAt = t; longFired = false; }
    else if (!longFired) return SHORT_PRESS;          // released before 1 s
  }
  if (down && !longFired && t - downAt > 1000) {
    longFired = true;
    return LONG_PRESS;
  }
  return NO_PRESS;
}

// ---------- Effects ----------
// Animations run on their own clock, animMs, which advances at animSpeed % of real time.
// Step-based effects (Comet, Confetti) do one step per 16 ms of animation time.
uint32_t animMs = 0;

void advanceAnimation() {
  static uint32_t last = millis(), frac = 0;
  uint32_t now = millis();
  frac += (now - last) * animSpeed;          // in 1/100 ms
  last = now;
  animMs += frac / 100;
  frac %= 100;
}

// How many 16 ms steps are due since the last call (capped so a big jump can't stall).
uint16_t stepsDue(uint32_t &lastStep) {
  uint32_t step = animMs / 16;
  if (step - lastStep > 50) lastStep = step - 50;
  uint16_t n = step - lastStep;
  lastStep = step;
  return n;
}

void doRainbow() {
  fill_rainbow_circular(leds, NUM_LEDS, animMs / 16);   // one full rainbow along the strip
}

void doComet() {
  static uint32_t lastStep = 0;
  static int pos = 0, dir = 1;
  for (uint16_t n = stepsDue(lastStep); n > 0; n--) {
    fadeToBlackBy(leds, NUM_LEDS, 40);
    leds[pos] = chosenColour();
    pos += dir;
    if (pos <= 0 || pos >= NUM_LEDS - 1) dir = -dir;
  }
}

void doConfetti() {
  static uint32_t lastStep = 0;
  static uint8_t h = 0;
  for (uint16_t n = stepsDue(lastStep); n > 0; n--) {
    fadeToBlackBy(leds, NUM_LEDS, 12);
    leds[random16(NUM_LEDS)] += CHSV(h++ + random8(64), 200, 255);
  }
}

void doBreathe() {                           // one breath every 5 s at normal speed
  uint8_t phase = (uint64_t)animMs * 256 / 5000;
  CRGB c = chosenColour();
  c.nscale8_video(map8(sin8(phase - 64), 20, 255));
  fill_solid(leds, NUM_LEDS, c);
}

void doSolid() {
  fill_solid(leds, NUM_LEDS, chosenColour());
}

void doFlash() {                             // on 0.5 s, off 0.5 s at normal speed
  bool on = (animMs % 1000) < 500;
  fill_solid(leds, NUM_LEDS, on ? chosenColour() : CRGB::Black);
}

void renderLeds() {
  advanceAnimation();
  if (!powerOn) {
    FastLED.clear();
  } else {
    switch (effect) {
      case RAINBOW:  doRainbow();  break;
      case COMET:    doComet();    break;
      case CONFETTI: doConfetti(); break;
      case BREATHE:  doBreathe();  break;
      case SOLID:    doSolid();    break;
      case FLASH:    doFlash();    break;
    }
  }
  FastLED.show();
}

// ---------- Drawing ----------
uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
uint16_t rgb565(const CRGB &c) { return rgb565(c.r, c.g, c.b); }

const uint16_t C_BLACK    = 0x0000;
const uint16_t C_WHITE    = 0xFFFF;
const uint16_t C_PANEL    = 0x2104;   // dark grey
const uint16_t C_ORANGE   = 0xFD20;
const uint16_t C_LABEL    = 0xC618;   // light grey
const uint16_t C_STATUS   = 0x7BEF;   // mid grey
const uint16_t C_ON       = 0x03E0;   // dark green
const uint16_t C_OFF      = 0x7800;   // maroon

// Text helpers: draw centred, or left-aligned and vertically centred
void textCentred(const char *s, int cx, int cy) {
  int16_t bx, by; uint16_t w, h;
  gfx->getTextBounds(s, 0, 0, &bx, &by, &w, &h);
  gfx->setCursor(cx - (int)w / 2 - bx, cy - (int)h / 2 - by);
  gfx->print(s);
}
void textLeft(const char *s, int x, int cy) {
  int16_t bx, by; uint16_t w, h;
  gfx->getTextBounds(s, 0, 0, &bx, &by, &w, &h);
  gfx->setCursor(x - bx, cy - (int)h / 2 - by);
  gfx->print(s);
}

void drawUI() {
  gfx->fillScreen(C_BLACK);

  // Effect buttons
  gfx->setFont(u8g2_font_helvB14_tr);
  for (uint8_t i = 0; i < NUM_EFFECTS; i++) {
    Rect r = effectBtn(i);
    bool sel = (i == effect);
    gfx->fillRoundRect(r.x, r.y, r.w, r.h, 10, sel ? C_ORANGE : C_PANEL);
    gfx->setTextColor(sel ? C_BLACK : C_WHITE);
    textCentred(effectNames[i], r.x + r.w / 2, r.y + r.h / 2);
  }

  // Brightness slider
  gfx->setTextColor(C_LABEL);
  textLeft("Bright", 8, brightTrack.y + brightTrack.h / 2);
  gfx->fillRoundRect(brightTrack.x, brightTrack.y, brightTrack.w, brightTrack.h, 10, C_PANEL);
  int fillW = map(brightness, 0, 255, 0, brightTrack.w);
  gfx->fillRoundRect(brightTrack.x, brightTrack.y, max(fillW, 20), brightTrack.h, 10, C_ORANGE);

  // Colour bar: hue gradient + warm-white zone
  textLeft("Colour", 8, colourTrack.y + colourTrack.h / 2);
  int hueW = colourTrack.w - whiteZone;
  for (int i = 0; i < hueW; i++) {
    CRGB c = CHSV(i * 255 / hueW, 255, 255);
    gfx->drawFastVLine(colourTrack.x + i, colourTrack.y, colourTrack.h, rgb565(c));
  }
  gfx->fillRect(colourTrack.x + hueW, colourTrack.y, whiteZone, colourTrack.h, rgb565(WARM_WHITE));
  uint8_t markHue = useCustom ? rgb2hsv_approximate(customColour).hue : userHue;
  int mx = (useWhite && !useCustom) ? colourTrack.x + hueW + whiteZone / 2
                                    : colourTrack.x + markHue * hueW / 255;
  gfx->drawRect(mx - 4, colourTrack.y - 4, 9, colourTrack.h + 8, C_WHITE);
  gfx->drawRect(mx - 3, colourTrack.y - 3, 7, colourTrack.h + 6, C_WHITE);

  // Power button
  gfx->fillRoundRect(powerBtn.x, powerBtn.y, powerBtn.w, powerBtn.h, 10,
                     powerOn ? C_ON : C_OFF);
  gfx->setFont(u8g2_font_helvB18_tr);
  gfx->setTextColor(C_WHITE);
  textCentred(powerOn ? "ON" : "OFF", powerBtn.x + powerBtn.w / 2, powerBtn.y + powerBtn.h / 2);

  // Status: estimated current (after brightness, capped by limiter) and fps
  uint32_t mA = 0;
  if (powerOn) {
    mA = (calculate_unscaled_power_mW(leds, NUM_LEDS) * brightness / 255) / 5;
    if (mA > MAX_MILLIAMPS) mA = MAX_MILLIAMPS;
  }
  char buf[64];
  snprintf(buf, sizeof(buf), "~%lu mA   %lu fps", (unsigned long)mA, (unsigned long)fps);
  gfx->setFont(u8g2_font_helvB14_tr);
  gfx->setTextColor(C_STATUS);
  textLeft(buf, 164, powerBtn.y + 13);
  if (progRunning) {
    gfx->setTextColor(C_ORANGE);
    textLeft("PROGRAM", 420, powerBtn.y + 13);
  }
  gfx->setTextColor(C_LABEL);
  textLeft(netText().c_str(), 164, powerBtn.y + 39);

  gfx->flush();
}

// ---------- Touch handling ----------
enum Slider { NONE, BRIGHT, COLOUR };

void handleTouch() {
  static bool wasTouching = false;
  static Slider active = NONE;

  int16_t x, y;
  bool touching = touchRead(x, y);

  if (touching && !wasTouching) {          // new tap
    active = NONE;
    for (uint8_t i = 0; i < NUM_EFFECTS; i++) {
      if (effectBtn(i).contains(x, y)) {
        stopProgram();
        effect = i;
        FastLED.clear();
        uiDirty = true;
      }
    }
    if (powerBtn.contains(x, y)) { stopProgram(); powerOn = !powerOn; uiDirty = true; }
    if (brightHit.contains(x, y)) active = BRIGHT;
    if (colourHit.contains(x, y)) active = COLOUR;
  }

  if (touching && active == BRIGHT) {      // drag brightness
    int cx = constrain(x, brightTrack.x, brightTrack.x + brightTrack.w);
    uint8_t b = map(cx, brightTrack.x, brightTrack.x + brightTrack.w, 4, 255);
    if (b != brightness) {
      brightness = b;
      FastLED.setBrightness(brightness);
      uiDirty = true;
    }
  }

  if (touching && active == COLOUR) {      // drag colour
    int hueW = colourTrack.w - whiteZone;
    int cx = constrain(x, colourTrack.x, colourTrack.x + colourTrack.w - 1);
    bool    newWhite = cx >= colourTrack.x + hueW;
    uint8_t newHue   = newWhite ? userHue : map(cx, colourTrack.x, colourTrack.x + hueW, 0, 255);
    if (newWhite != useWhite || newHue != userHue || useCustom) {   // redraw only on a change
      useCustom = false;
      useWhite = newWhite;
      userHue  = newHue;
      uiDirty  = true;
    }
  }

  if (!touching) active = NONE;
  wasTouching = touching;
}

// ---------- Block program ----------
// The web page turns the blocks into a list of steps:
enum OpCode : uint8_t {
  OP_EFFECT = 1,   // a = effect 0..4
  OP_COLOUR = 2,   // a = 0xRRGGBB
  OP_WHITE  = 3,   // warm white
  OP_BRIGHT = 4,   // a = percent 1..100
  OP_WAIT   = 5,   // a = milliseconds
  OP_OFF    = 6,   // lights off
  OP_LOOP   = 7,   // a = repeat count, 0 = forever
  OP_END    = 8,   // end of the innermost loop
  OP_SPEED  = 9,   // a = animation speed % (100 = normal)
};
#define MAX_OPS        500
#define MAX_LOOP_DEPTH  16

Op        prog[MAX_OPS];
uint16_t  progLen = 0;
bool      progRunning = false;
int       pc = -1;               // step being run (the web page highlights its block)
bool      waiting = false;
uint32_t  waitUntil = 0;
LoopFrame loopStack[MAX_LOOP_DEPTH];
uint8_t   loopDepth = 0;

// Handed over from the web server task to loop()
Op            pendingProg[MAX_OPS];
uint16_t      pendingLen = 0;
volatile bool pendingRun = false, pendingStop = false;

void startProgram() {
  pc = 0; loopDepth = 0; waiting = false;
  animSpeed = 100;                           // each run starts at normal speed
  progRunning = progLen > 0;
  uiDirty = true;
}

void stopProgram() {
  animSpeed = 100;                           // the touch screen always runs at normal speed
  if (!progRunning) return;
  progRunning = false; pc = -1; waiting = false;
  File f = LittleFS.open("/autorun", "w");   // stay stopped after a restart
  if (f) { f.print("0"); f.close(); }
  uiDirty = true;
}

void runProgram() {
  if (!progRunning) return;
  if (waiting) {
    if ((int32_t)(millis() - waitUntil) < 0) return;
    waiting = false;
    pc++;
  }
  for (int steps = 0; steps < 64; steps++) {      // guard against loops with no wait
    if (pc >= progLen) {                          // reached the end: keep the last effect
      progRunning = false; pc = -1; uiDirty = true;
      return;
    }
    const Op &op = prog[pc];
    switch (op.code) {
      case OP_EFFECT:
        effect = op.a % NUM_EFFECTS; powerOn = true; FastLED.clear(); uiDirty = true; pc++;
        break;
      case OP_COLOUR:
        customColour = CRGB((op.a >> 16) & 0xFF, (op.a >> 8) & 0xFF, op.a & 0xFF);
        useCustom = true; useWhite = false; uiDirty = true; pc++;
        break;
      case OP_WHITE:
        useWhite = true; useCustom = false; uiDirty = true; pc++;
        break;
      case OP_BRIGHT:
        brightness = constrain((int)(op.a * 255 / 100), 4, 255);
        FastLED.setBrightness(brightness); uiDirty = true; pc++;
        break;
      case OP_WAIT:
        waitUntil = millis() + op.a; waiting = true;
        return;
      case OP_OFF:
        powerOn = false; uiDirty = true; pc++;
        break;
      case OP_SPEED:
        animSpeed = op.a; pc++;
        break;
      case OP_LOOP:
        loopStack[loopDepth++] = {(uint16_t)pc, op.a};   // depth checked when loaded
        pc++;
        break;
      case OP_END: {
        LoopFrame &f = loopStack[loopDepth - 1];
        if (f.left == 0 || --f.left > 0) pc = f.start + 1;   // go round again
        else { loopDepth--; pc++; }
        break;
      }
      default:
        pc++;
    }
  }
}

// Check and convert the JSON step list from the web page. Returns an error or "".
String parseProgram(JsonArray arr, Op *out, uint16_t &len) {
  if (arr.isNull()) return "missing prog";
  if (arr.size() == 0) return "the program is empty";
  if (arr.size() > MAX_OPS) return "the program is too long";
  int depth = 0;
  len = 0;
  for (JsonArray step : arr) {
    uint8_t code = step[0] | 0;
    uint32_t a = 0;
    switch (code) {
      case OP_EFFECT: a = step[1] | 0; if (a >= NUM_EFFECTS) return "bad effect"; break;
      case OP_COLOUR: a = ((uint32_t)(step[1] | 0) & 0xFF) << 16 | ((uint32_t)(step[2] | 0) & 0xFF) << 8 | ((uint32_t)(step[3] | 0) & 0xFF); break;
      case OP_WHITE:  break;
      case OP_BRIGHT: a = constrain(step[1] | 50, 1, 100); break;
      case OP_WAIT:   a = constrain(step[1] | 1000, 50, 86400000); break;
      case OP_OFF:    break;
      case OP_SPEED:  a = constrain(step[1] | 100, 10, 1000); break;
      case OP_LOOP:   a = step[1] | 0; if (++depth > MAX_LOOP_DEPTH) return "loops nested too deep"; break;
      case OP_END:    if (--depth < 0) return "unbalanced loops"; break;
      default:        return "unknown step";
    }
    out[len++] = {code, a};
  }
  if (depth != 0) return "unbalanced loops";
  return "";
}

void loadSavedProgram() {
  File f = LittleFS.open("/prog.bin", "r");
  if (!f) return;
  size_t n = f.read((uint8_t *)prog, sizeof(prog));
  f.close();
  progLen = n / sizeof(Op);
  f = LittleFS.open("/autorun", "r");
  bool autorun = f && f.read() == '1';
  if (f) f.close();
  Serial.printf("Saved program: %u steps, autorun %d\n", progLen, autorun);
  if (autorun) startProgram();
}

// ---------- WiFi ----------
enum NetState { NET_CONNECTING, NET_STA, NET_AP };
NetState netState = NET_CONNECTING;
uint32_t netStart = 0, netRetry = 0;
AsyncWebServer server(80);

String netText() {
  switch (netState) {
    case NET_CONNECTING: return String("Joining ") + WIFI_SSID + "...";
    case NET_STA:
      if (WiFi.status() != WL_CONNECTED) return "WiFi lost, reconnecting...";
      return String(HOSTNAME) + ".local   " + WiFi.localIP().toString();
    case NET_AP:  return String("WiFi ") + AP_SSID + "   " + WiFi.softAPIP().toString();
  }
  return "";
}

void wifiBegin() {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  netStart = netRetry = millis();
}

void wifiLoop() {
  static bool wasConnected = false;
  if (netState == NET_CONNECTING) {
    if (WiFi.status() == WL_CONNECTED) {
      netState = NET_STA;
      MDNS.begin(HOSTNAME);
      MDNS.addService("http", "tcp", 80);
      Serial.printf("WiFi: http://%s.local/  http://%s/  (%d dBm)\n",
                    HOSTNAME, WiFi.localIP().toString().c_str(), WiFi.RSSI());
      uiDirty = true;
    } else if (millis() - netStart > 30000) {             // give up: start our own network
      WiFi.disconnect(true);
      WiFi.mode(WIFI_AP);
      WiFi.softAP(AP_SSID, AP_PASS);
      MDNS.begin(HOSTNAME);
      MDNS.addService("http", "tcp", 80);
      netState = NET_AP;
      Serial.printf("WiFi: own network %s, http://%s/\n", AP_SSID, WiFi.softAPIP().toString().c_str());
      uiDirty = true;
    } else if (millis() - netRetry > 5000) {               // the router often refuses the first try
      netRetry = millis();
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
  }
  bool connected = WiFi.status() == WL_CONNECTED;
  if (netState == NET_STA && connected != wasConnected) uiDirty = true;
  wasConnected = connected;
}

// ---------- Web server ----------
void sendAsset(AsyncWebServerRequest *req, const char *type, const uint8_t *data, size_t len,
               bool gz, bool cache) {
  AsyncWebServerResponse *r = req->beginResponse(200, type, data, len);
  if (gz) r->addHeader("Content-Encoding", "gzip");
  r->addHeader("Cache-Control", cache ? "max-age=86400" : "no-cache");
  req->send(r);
}

void webBegin() {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
    sendAsset(req, "text/html", index_html, index_html_len, true, false);
  });
  server.on("/blockly.js", HTTP_GET, [](AsyncWebServerRequest *req) {
    sendAsset(req, "application/javascript", blockly_js, blockly_js_len, true, true);
  });
  server.on("/en.js", HTTP_GET, [](AsyncWebServerRequest *req) {
    sendAsset(req, "application/javascript", en_js, en_js_len, true, true);
  });
  server.on("/media/sprites.png", HTTP_GET, [](AsyncWebServerRequest *req) {
    sendAsset(req, "image/png", sprites_png, sprites_png_len, false, true);
  });

  server.on("/api/program", HTTP_GET, [](AsyncWebServerRequest *req) {
    if (LittleFS.exists("/ws.json")) req->send(LittleFS, "/ws.json", "application/json");
    else req->send(200, "application/json", "{}");
  });

  server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest *req) {
    char buf[120];
    snprintf(buf, sizeof(buf),
             "{\"running\":%s,\"pc\":%d,\"effect\":%u,\"power\":%s,\"bright\":%u,\"speed\":%u}",
             progRunning ? "true" : "false", progRunning ? pc : -1, effect,
             powerOn ? "true" : "false", brightness, animSpeed);
    req->send(200, "application/json", buf);
  });

  server.on("/api/stop", HTTP_POST, [](AsyncWebServerRequest *req) {
    pendingStop = true;
    req->send(200, "text/plain", "ok");
  });

  auto *runHandler = new AsyncCallbackJsonWebHandler("/api/run",
    [](AsyncWebServerRequest *req, JsonVariant &json) {
      if (pendingRun) { req->send(503, "text/plain", "busy, try again"); return; }
      uint16_t len = 0;
      String err = parseProgram(json["prog"].as<JsonArray>(), pendingProg, len);
      if (err.length()) { req->send(400, "text/plain", err); return; }

      File f = LittleFS.open("/prog.bin", "w");
      if (f) { f.write((const uint8_t *)pendingProg, len * sizeof(Op)); f.close(); }
      f = LittleFS.open("/ws.json", "w");
      if (f) { f.print(json["ws"].as<const char *>()); f.close(); }
      f = LittleFS.open("/autorun", "w");
      if (f) { f.print("1"); f.close(); }

      pendingLen = len;
      pendingRun = true;                    // loop() picks it up
      req->send(200, "text/plain", "ok");
    });
  runHandler->setMethod(HTTP_POST);
  runHandler->setMaxContentLength(128 * 1024);
  server.addHandler(runHandler);

  server.onNotFound([](AsyncWebServerRequest *req) { req->send(404, "text/plain", "not found"); });
  server.begin();
}

// ---------- Display ----------
bool displayBegin() {
  pinMode(PIN_DISPLAY_POWER, OUTPUT);
  digitalWrite(PIN_DISPLAY_POWER, HIGH);
  delay(10);
  if (!gfx->begin()) return false;
  bus->beginWrite();                       // the driver never sets brightness:
  bus->writeC8D8(0x51, PANEL_BRIGHTNESS);  // without this the panel stays dark
  bus->endWrite();
  gfx->setRotation(1);                     // landscape 536x240
  gfx->fillScreen(C_BLACK);
  gfx->flush();
  return true;
}

// ---------- Setup / loop ----------
void setup() {
  pinMode(PIN_BTN_MODE, INPUT_PULLUP);

  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);                // don't stall when no Serial Monitor is open

  if (!displayBegin()) Serial.println("Display init failed (is PSRAM set to OPI?)");

  touchBegin();

  FastLED.addLeds<LED_TYPE, DATA_PIN, COLOR_ORDER>(leds, NUM_LEDS);
  FastLED.setMaxPowerInVoltsAndMilliamps(5, MAX_MILLIAMPS);
  FastLED.setBrightness(brightness);
  FastLED.clear(true);

  if (!LittleFS.begin(true)) Serial.println("LittleFS mount failed");
  loadSavedProgram();

  wifiBegin();
  webBegin();
  Serial.println("WS2812BXmas started");
}

void loop() {
  switch (readModeButton()) {
    case SHORT_PRESS: stopProgram(); effect = (effect + 1) % NUM_EFFECTS; FastLED.clear(); uiDirty = true; break;
    case LONG_PRESS:  stopProgram(); powerOn = !powerOn; uiDirty = true; break;
    default: break;
  }

  if (pendingRun) {                        // new program from the web page
    memcpy(prog, pendingProg, pendingLen * sizeof(Op));
    progLen = pendingLen;
    pendingRun = false;
    startProgram();
  }
  if (pendingStop) { pendingStop = false; stopProgram(); }
  runProgram();
  wifiLoop();

  EVERY_N_MILLISECONDS(20) { handleTouch(); }

  static uint32_t frames = 0;
  EVERY_N_MILLISECONDS(16) { renderLeds(); frames++; }

  EVERY_N_SECONDS(1) { fps = frames; frames = 0; uiDirty = true; }

  EVERY_N_MILLISECONDS(40) {               // redraw at most 25x per second
    if (uiDirty) { drawUI(); uiDirty = false; }
  }
}
