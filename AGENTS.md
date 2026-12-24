# yomu-mini

EPUB, plain-text, DRM-free MOBI/AZW3, and YTC reader firmware for the Xteink X4 Classic. The checkout directory is `yomu-mini`; on the device the product name is `yomu` and SD state lives in `/.yomu`.

## Device and Books

- Target: Xteink X4 Classic (`env:x4c`), pure ESP-IDF 5.5 (`framework = espidf`), ESP32-S3, 16 MB flash, 8 MB octal PSRAM, 1-bit SDMMC, 800×480 landscape panel painted as 480×800 portrait in 1-bit black-and-white.
- Supported books: `.epub`, `.txt`, DRM-free reflowable `.mobi`, `.azw3`, `.azw`, and `.ytc` (v1 self-contained 1-bit books with embedded glyph dictionary, chunked glyph streams, and cropped pre-transposed bitmaps). Leave `.xtch`, `.xtc`, encrypted books, fixed-layout EPUB/MOBI books, and KFX unsupported.
- User-facing UI strings live in `src/ui/UiText.h` and stay Japanese (CJK must fit firmware `jp_12`; Latin uses built-in Ubuntu 12). Logs stay English.

## Architecture

The app is split into `src/app/` (settings, power, input, book cache, reading font, rolling SD log), `src/ui/` (screen stack, list UI, `UiText`), `src/update/` (SD OTA), `src/network/` (Wi-Fi + resumable CRC-verified transfer server + gzipped `src/network/html/file_manager.html` + browser clock sync), and `src/screens/`.

The reading pipeline is three stages:

- `lib/ingest/` — unpack `.epub`, `.mobi`/`.azw3`/`.azw`, or `.txt` into packed `Atom` streams (`IRAF`), chapter tables, and 1-bit dithered picture sidecars (`PIC4`). Does not depend on `lib/typeset/`.
- `lib/typeset/` — `Kinsoku` + `PageLayouter` (`Atom` → positioned `GlyphRun`s). Depends on `lib/ingest/` (`Atom.h`) only.
- `lib/Book/` — `TypesetBook` orchestrates incremental ingest, SD-backed page indexing (`TID9`/`TIDB`), and 1-bit painting (`TypesetBookPaint.cpp`) onto `Gfx` using `lib/ReadFace/`; `YtcBook` streams `.ytc` v1 books (dedicated LRU glyph cache, `ScratchHeap`-backed prefetched page buffer, chunked glyph streams, and raw/DEFLATE/column-XOR bitmaps via `lib/Miniz/`) directly onto `Gfx`.

## Build and Tests

- Native host tests (ingest + typeset + TTC collection utils + YTC, via POSIX HAL shims in `test/port/`):
  ```bash
  make test
  ```
- Firmware build (`env:x4c`):
  ```bash
  pio run
  ```
- After a C++ header or signature change, recompile every affected object (`make clean && make test` for host).

## Git and Docs

- One commit is one focused change. Commit only when asked; do not push unless asked.
- Update any doc or skill a code change makes stale (`README.md`, `AGENTS.md`, `.skills/`). Leave facts in the code or a brief comment when that is enough.

## Skills

`.skills/` contains `heap-discipline`, `control-flow-clarity`, `hal-and-abstractions`, `scope-discipline`, `refactor-for-review`, and `yomu-typeset`.
