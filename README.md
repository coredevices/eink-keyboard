# eink-keyboard

200×200 4-shade grayscale 30 fps iPhone Light keyboard typing demo for the **Waveshare ESP32-S3-ePaper-1.54 V2** (SSD1681), driven live over USB-Serial/JTAG from a local browser page.

Built on top of [kuslota/InkBoy](https://github.com/kuslota/InkBoy) (`epd_fast` + `ssd1681_fast` per-pixel optical grayscale planner, vendored self-contained in `components/`). See `docs/INKBOY_README.md`, `LICENSE`, and `THIRD_PARTY_NOTICES.md` for upstream credits and panel safety notes.

## Features

- **Native 200×200 4-shade grayscale** (`GAME_VIEW_FULL` in `epd_fast`): white keycaps, light-gray keyboard tray, dark-gray modifiers and 1 px bottom shadows, black glyphs.
- **Authentic iPhone Light keyboard proportions**: 4-row QWERTY layout (`y = 62..199`), half-pitch stagger, `⇧` / `⌫` icons, `123` / `#+=` symbol pages (auto-switching when typing digits or symbols), and a single-line rounded iMessage input pill with blinking cursor on top.
- **2-bit anti-aliased Apple SF Pro typography** (`main/ios_font.h`, generated from macOS `SFNS.ttf` by `tools/gen_ios_font.py`).
- **30 fps animations**: multi-frame grow/hold/shrink floating iOS teardrop callout balloons (including asymmetric edge-key popups on `Q`/`P`/`1`/`0`, up to 4 concurrent popups for rapid typing), live Shift/Caps uppercase-lowercase flip, and a top-right `XX.X FPS` readout.
- **Soft synthesized iOS key clicks** over the Waveshare ES8311 speaker (toggleable live from the webpage).
- **Panel safety**: passes `tools/check_safety.py`; cursor blink stops after 15 s of inactivity and InkBoy's 750 ms idle analog power-off puts the panel at 0 V between typing sessions.
- **Also included**: press `Esc` (or board BOOT/PWR) for InkBoy's Home menu (`IPHONE KEYBOARD`, bundled `PLAY BIG2SMALL`, `SETTINGS` -> Display / Grayscale Tuning / Transition Test, `POWER OFF`).

## Hardware

Supported boards:
- **Waveshare ESP32-S3-ePaper-1.54 V2** (`esp32s3`, 200×200 SSD1681, 8 MB flash, 8 MB Octal PSRAM, ES8311 speaker, USB-Serial/JTAG)
- **SQFMI Watchy v1.0** (`esp32` ESP32-PICO-D4, 200×200 SSD1681, 4 MB flash, no PSRAM, CP2104 UART0, VSPI SCK=18/MOSI=23/CS=5/DC=10/RST=9/BUSY=19; top-left GPIO25 = Clean Refresh, bottom-left GPIO26 = Clear)
- **Xteink X4 Pro** (`esp32s3`, `-DBOARD=x4pro`, 480×800 UC8279 `0x68` + GT911 capacitive touchscreen @ `0x5D`, 16 MB flash, 8 MB Octal PSRAM, USB-Serial/JTAG):
  - Active fast 4-shade grayscale refresh strictly constrained to the bottom `480×400` half (`y = 400..799`), with asymmetric 1F-black/3F-white clearing + bounce-through-white so teardrop callouts leave zero ghosting.
  - Dedicated Core-1 interrupt-driven GT911 touch reader + 5-finger per-ID multi-touch rollover (verified 15+ taps/sec with 0 dropped keys, even mid-scan).
  - Forgiving touch hitboxes with dynamic next-letter bias + 5,231-word keyboard-weighted autocorrect & 3-slot QuickType bar + alternating iMessage chat bubbles in the top half (`y = 56..399`) on Send (`↑` or `return`).
  - Back GPIO0 = Clean Refresh, Down GPIO7 = Clear, Up GPIO3 = cycle `CLEAN`/`FAST`/`CRISP` drive profile.

## Build & Flash (ESP-IDF v5.5+)

### Waveshare ESP32-S3-ePaper-1.54 V2 (`esp32s3`)

```sh
idf.py set-target esp32s3
idf.py build
python3 tools/check_safety.py
idf.py -p /dev/cu.usbmodem1034301 flash
```

### Watchy v1.0 (`esp32`)

```sh
idf.py -B build-watchy -DIDF_TARGET=esp32 -DSDKCONFIG=build-watchy/sdkconfig -DSDKCONFIG_DEFAULTS=sdkconfig.watchy build
python3 tools/check_safety.py --config build-watchy/sdkconfig
idf.py -B build-watchy -p /dev/cu.usbserial-00C0AC9C flash
```

### Xteink X4 Pro (`esp32s3`, `-DBOARD=x4pro`)

```sh
idf.py -B build-x4pro -DIDF_TARGET=esp32s3 -DBOARD=x4pro -DSDKCONFIG=build-x4pro/sdkconfig -DSDKCONFIG_DEFAULTS=sdkconfig.x4pro build
idf.py -B build-x4pro -p /dev/cu.usbmodem1034301 flash
```

Host PNG/PGM visual preview for Xteink X4 Pro (`480×800`):

```sh
cc -O2 -DHOST_PREVIEW -Imain main/ios_keyboard_x4pro.c -lm -o /tmp/x4_prev && /tmp/x4_prev /tmp/x4pro_preview.pgm
```

## Live Typing Webpage

Requires Python 3 + `pyserial`:

```sh
pip install pyserial
# Single board (Waveshare or Watchy):
python3 tools/web_keyboard.py --port /dev/cu.usbserial-00C0AC9C --http-port 8765

# Or drive BOTH boards simultaneously side-by-side:
python3 tools/web_keyboard.py --port /dev/cu.usbmodem1034301 /dev/cu.usbserial-00C0AC9C --http-port 8765
```

Open **http://127.0.0.1:8765** and start typing on your computer keyboard. Controls on the page:
- **Auto-Type Demo** — types a sample phrase automatically at human cadence
- **Key Clicks: ON / OFF** — toggles speaker audio
- **123 / ABC**, **Clear**, **Clean Refresh**, **InkBoy Home (Esc)**

For playing bundled Big2Small via browser (`Esc` -> `PLAY BIG2SMALL`), use `tools/web_gamepad.py` on the same serial port.

## Host Visual Preview & Font Regeneration

Inspect exact 200×200 4-shade renders on macOS without flashing:

```sh
cc -O2 -Wall -Wextra -DHOST_PREVIEW main/ios_keyboard.c -lm -o /tmp/ios_kb_preview
/tmp/ios_kb_preview
# Writes /tmp/ios_kb_preview_{mid,edge_q,123}.pgm
```

Regenerate `main/ios_font.h` (macOS with Pillow installed):

```sh
python3 tools/gen_ios_font.py
```

## Serial Protocol (`115200` over USB-Serial/JTAG)

- `0xA7 0x01 <ascii>`: Key down (`0x20..0x7E`, `0x08` Backspace, `0x0D` Return)
- `0xA7 0x02 <ascii>`: Key up
- `0xA7 0x03 <ctl>`: Control (`1/2` Shift down/up, `3/4` Caps on/off, `5/6/7` page 123/#+=/ABC, `8` Clear, `9/10` Sound on/off, `11` Clean full refresh, `12` Cycle X4 Pro profile, `13` Dump X4 Pro state)
- `0xA8 <count> [<id> <x:le16> <y:le16>]*count`: Inject simulated GT911 touch frames into X4 Pro (`tools/test_fast_touch.py`; `0xA8 0xFF` queries state)
- `0xA6 0x01`: Hardware `INPUT_BACK` (return to InkBoy Home / back in menus)
- `0xA5 <mask>`: 8-bit Game Boy button mask (`web_gamepad.py`)
