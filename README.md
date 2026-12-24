# yomu

EPUB, plain-text, DRM-free MOBI/AZW3, and YTC reader for the Xteink X4 Classic. This checkout is `yomu-mini`. On the device the name is yomu. Books are `.epub`, `.mobi`, `.azw3`, `.azw`, `.txt`, and `.ytc` (v1 self-contained 1-bit books with an embedded glyph dictionary, chunked glyph-stream text pages, and pre-transposed bitmap image pages) files on the SD card. Reflowable books are typeset on device; `.ytc` pages are rendered directly. It does not read `.xtch` or `.xtc`.

The panel is 800×480 landscape. UI and pages are 480×800 portrait. Book unpacking lives in `lib/ingest`, page layout lives in `lib/typeset`, and `lib/Book` drives both and paints 1-bit pages on the device.

## Layout

```
src/main.cpp          boot + loop
src/app/              settings, book cache, reading font, input, power, rolling SD log
src/ui/               screen stack, list UI, localized UI text
src/update/           SD firmware image verification + OTA flashing
src/network/          Wi-Fi, resumable CRC-verified file transfer, browser clock sync
src/screens/          home, browser, reader, chapters, settings, fonts, update
lib/hal               X4 Classic ESP-IDF hardware drivers (GPIO buttons, CW2017, PCF8563, QMI8658, deep sleep)
lib/Gfx               portrait framebuffer + UI text
lib/ingest            EPUB, MOBI/AZW3, text → Atom IR + 1-bit picture sidecar
lib/typeset           Kinsoku and page layout (Atom IR → GlyphRuns)
lib/Book              book session, SD page index, and 1-bit paint
lib/ReadFace          TrueType glyphs cached as 1-bit em boxes + TTC collection support
lib/EpdFont           Ubuntu UI fonts + jp_12 fallback
lib/FreeInkFont       vendored TrueType/FreeType rasterizer
test/                 native host tests (`make test`) with POSIX HAL shims
```

Settings, fonts, and per-book progress live in `/.yomu` on the SD card. A card that still has `/.crossjp` is renamed to `/.yomu` on boot.
INF and ERR logs are appended to `/.yomu/log.txt` (rolled to `/.yomu/log.1.txt` past 64 KB, deferred during active uploads). DBG and per-page timing lines stay on the Serial console. Clock time and timezone sync automatically from the browser when opening Wi-Fi file transfer.

Firmware update from SD (same idea as CrossPoint):

- Settings → **Update firmware** → pick a `.bin` → confirm.
- Recovery picker: hold **Down + Power** at wake (side-right + power). Side-left is GPIO0, a boot strap. Back returns to home.

Reading reflowable books needs an OpenType or TrueType font file. Put a `.ttf`, `.otf`, or `.ttc` in `/.yomu/fonts/` and select it. There is no built-in reading face. (Self-contained `.ytc` books open without a reading font.) Both TrueType (`\0\1\0\0`/`true`) and OpenType/CFF (`OTTO`, such as Hiragino Mincho) faces are supported, including individual faces inside a `.ttc` collection (selectable in Settings → Fonts or via the Wi-Fi file transfer web UI). If a separate font file containing `gothic` or `sans` in its name is present in `/.yomu/fonts/`, it is automatically used for CSS sans/gothic runs. Horizontal Latin uses proportional advances from the face. Vertical punctuation uses the face's vertical metrics when it has them.

The stock Xteink updater is gone once this firmware is installed.

## Build

One env, `x4c`: ESP-IDF 5.5 on ESP32-S3, 16 MB flash, 8 MB octal PSRAM, 1-bit SDMMC.

```bash
make test            # native host tests (ingest, typeset, TTC)
pio run              # env:x4c
pio run -e x4c -t upload
pio device monitor
```

## Release

Bump `[yomu] version` in `platformio.ini` to match the tag, push `develop`, then:

```bash
git tag -a v0.1.0 -m "v0.1.0"
git push origin v0.1.0
```

GitHub Actions builds `yomu-x4c.bin` and attaches it to a GitHub Release for that tag.
