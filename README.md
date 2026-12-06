# WS2812B Xmas Lights: LilyGo T-Display S3 AMOLED Touch

Controller for a 144-LED WS2812B strip, built on a **LilyGo T-Display S3 AMOLED Touch** (ESP32-S3, 1.91" 536×240 screen).

- **Touch screen:** pick an animation, then drag the brightness and colour sliders. There is also an on/off button.
- **Block-programming web page:** build a light show with drag-and-drop blocks ([Blockly](https://developers.google.com/blockly)), for example "repeat forever: Rainbow, wait 20 s, red Comet, wait 15 s". The board serves the page itself, so it works without internet.
- **Six animations:** Rainbow, Comet, Confetti, Breathe, Solid and Flash. You can set the colour, brightness and speed.

## Hardware

| From | To |
|---|---|
| GPIO1 | 74AHCT125 1A (pin 2) |
| 74AHCT125 1OE (pin 1) | GND |
| 74AHCT125 VCC (pin 14) / GND (pin 7) | 5V / GND |
| 74AHCT125 1Y (pin 3) | 330 Ω → strip DIN |
| Strip 5V / GND | 5V power supply (10 A for 144 LEDs) |

- **Shared ground:** connect all the grounds together: supply, strip, 74AHCT125 and board.
- **Level shifter:** the 74AHCT125 raises the ESP32's 3.3 V data signal to the 5 V the strip expects.
- **Pins to keep free:** the board's display uses 5, 6, 7, 17, 18, 38, 47 and 48, and the touch screen uses 2, 3 and 21.

## Building

1. Install the **esp32 core by Espressif** (3.x) in the Arduino IDE.
2. Install these libraries with the Library Manager:
   - FastLED (3.7 or newer)
   - GFX Library for Arduino (Arduino_GFX)
   - U8g2
   - ESP Async WebServer and Async TCP (by ESP32Async)
   - ArduinoJson (7.x)
3. Copy `secrets.example.h` to `secrets.h` and fill in your WiFi name and password.
4. Choose these board settings:
   - Board: **ESP32S3 Dev Module**
   - USB CDC On Boot: **Enabled**
   - PSRAM: **OPI PSRAM**
   - Flash Size: **16MB**
   - Partition Scheme: **8M with spiffs (3MB APP/1.5MB SPIFFS)**. The sketch is about 1.35 MB, too big for the default scheme.

   With arduino-cli:
   ```
   arduino-cli compile --upload -p <port> \
     --fqbn esp32:esp32:esp32s3:CDCOnBoot=cdc,FlashSize=16M,PSRAM=opi,PartitionScheme=default_8MB .
   ```

## Using it

**Address:** after it starts, the bottom line of the screen shows where to find the page, for example `xmas.local 192.168.1.50`. Open `http://xmas.local/` or that IP address in a browser on the same network.

**Fallback network:** if the board can't join your WiFi within 30 seconds, it starts its own network (`AP_SSID` and `AP_PASS` in `secrets.h`). The page is then at `http://192.168.4.1/`.

**Blocks:** put blocks under **when lights start**, then press **▶ Run**. The program is saved on the board and starts again after a power cut. While it runs, the block that's playing is highlighted.

| Category | Blocks |
|---|---|
| Animations | show Rainbow / Comet / Confetti / Breathe / Solid / Flash, lights off |
| Colour | set colour (colour picker), set colour warm white, set brightness % |
| Timing | wait N seconds, set speed % (100 = normal) |
| Loops | repeat forever, repeat N times |

**Taking control back:** tapping an effect or ON/OFF on the screen, pressing **BOOT**, or pressing **■ Stop** on the page stops the program and hands control back to the touch screen. On the BOOT button, a short press goes to the next effect and a 1-second hold turns the lights on or off.

## Editing the web page

The page is in `web/index.html`. The firmware serves a gzipped copy that is built into `web_assets.h`. After editing the page, regenerate that file:

```
python3 tools/make_web_assets.py
```

## Files

| Path | What it is |
|---|---|
| `WS2812BXmas.ino` | Firmware: LEDs, touch screen UI, block-program runner, WiFi and web server |
| `web/index.html` | Block editor page |
| `web/blockly/` | Blockly 10.4.3 (Apache 2.0, see `web/blockly/LICENSE`) |
| `web_assets.h` | Generated: gzipped page and Blockly, built into the firmware |
| `tools/make_web_assets.py` | Regenerates `web_assets.h` |
| `secrets.example.h` | Template for `secrets.h` (WiFi details, not committed) |
