---
name: yomu-typeset
description: "Constraints and cache invariants for yomu-mini's 3-stage Japanese reader pipeline (lib/ingest, lib/typeset, lib/Book, lib/ReadFace). Use when editing ingest, AtomFile, Mobi, Epub, FaceCss, Layout, Kinsoku, TypesetBook, 1-bit page painting, TTC face selection, or host tests in test/."
---

# Typesetter and Ingest Pipeline

The reader is split into three stages: `lib/ingest/` (unpacking to `Atom` IR + 1-bit pictures), `lib/typeset/` (`Atom` → `GlyphRun`), and `lib/Book/` (`TypesetBook` session, SD page index, and 1-bit paint). Keep `lib/ingest/` free of any `#include "Layout.h"` or `Kinsoku.h` dependency; shared IR types live in `lib/ingest/src/Atom.h`.

## SD Cache Files and Magics (`/.yomu/`)

Keep filename prefixes collision-free (all hashed by FNV-1a of the book path):

- `a_<hash>.bin` / `b_<hash>.bin` — atom stream (`IRAF`, `ts::kAtomMagic` `0x46415249`). Carries bold, em-scale, `box` (囲み罫 id), `shade`, `rulePx`/`ruleEm`/`ruleRoot`/`ruleSides`, `family` (0 body, 2 gothic), and column break gaps.
- `i_<hash>.bin` — 1-bit dithered picture sidecar (`PIC4`, `ts::kPictureMagic`).
- `t_<book>_<face>.bin` — page index (`TID9` finished, `TIDB` partial; 7-byte records). Page indexes stay on SD; never hold a RAM vector per page.
- `c_<hash>.bin` — chapter sidecar (`CHT3`).
- `s_<hash>.bin` — incremental ingest cursor (`SPN1`).
- `p_<hash>.bin` — **reading progress** (`ReaderScreen.cpp`). Never reuse `p_` for ingest caches.
- `m_<hash>.bin` / `r_<hash>.ml` — MOBI/KF8 plan (`MRP6`, `ts::MobiBook::kPlanMagic`) and unpacked markup. `BookCache::removeFor` and `clearAll` clean these alongside the other prefixes.

When bumping an IR, plan, or index layout assumption, bump its magic so stale caches rebuild cleanly.

## CSS, Borders, Shading, Pictures, and Gothic

- `FaceCss.cpp` parses simple selectors (`tag`, `.cls`, `tag.cls`, plus `.vrtl`/`.hltr` writing-mode guards), `font-weight`, `font-size` (`%`/`em`/`rem`), `font-family` (`kFaceSans` = 2), `border`/`border-style`/`border-width`, and `background-color` (`shade`).
- `ReadFace.cpp` rasterizes smooth 8-bit coverage (`monochrome = false`, `Auto` hinting, stem darkening) and quantizes at `kInkThreshold = 82` (`0.32` coverage) into the 1-bit PSRAM glyph cache so thin Mincho hairlines stay continuous while dense kanji counters stay open.
- Vertical text applies OpenType `vert` (`vertGlyphId`) across full-em body runs, vertical ruby runs, and `blitCell`. Rotated 90° CW vertical Latin runs route through `blitCell` and share a baseline rather than centering each glyph box.
- `TypesetBookPaint.cpp` renders everything in 1-bit black-and-white:
  - Borders honor `rulePx`, `ruleEm` (`ruleRoot` for `rem`), and partial `ruleSides` (`kBorderTop | kBorderRight | kBorderBottom | kBorderLeft`, `0` = all 4 sides), falling back to `em * 6 / 100`.
  - Background `shade` (`2..255`) paints before glyphs using ordered 8×8 Bayer stippling capped at 16/64 (25%) density so black kanji on top stay legible.
  - `kRunGothic` uses the optional secondary gothic `ReadFace` (auto-discovered from `/.yomu/fonts/` when a filename contains `gothic` or `sans` and differs from the primary face; 128 KB LRU, no ruby), falling back to the primary face per glyph.
- `PicturePage.cpp` / `PictureDither.h` parse JPEG EXIF orientation (`1..8`), classify fitted images (`isLineArtImage`: mid-tones `<= 1/12` → `cutRow` at `<= 173`; photos → Floyd–Steinberg `ditherRow` with pure white/black margin clamping).
- Body em size (`settings.fontEmPx`: 56..70 in 2px steps) and text vertical margin (`settings.topMarginPx`: 4..16 in 2px steps; full-page pictures remain full bleed) are mixed into the page-index filename hash in `TypesetBook::indexPath()`.

## Fonts and `.ttc` Collections

- `lib/FreeInkFont` compiles FreeType's `truetype`, `cff`, `psaux`, `sfnt`, `smooth`, and `autofit` modules and passes `faceIndex` natively to `FT_New_Memory_Face` / `FT_Open_Face`.
- `ttc::inspectCollection` and `ttc::resolveFace` in `lib/ReadFace/TtcUtil.h` enumerate and validate both TrueType (`0x00010000`/`'true'`) and OpenType/CFF (`'OTTO'`) faces inside `.ttc` collections.
- `ReadFace::loadTableCache` caches the TTC header, face directory, and non-outline tables (skipping `glyf`, `CFF `, and `CFF2`) in PSRAM; `ReadFace::loadVert` resolves `faceIndex_` directly against the TTC offset table.
- `ReadFace::metricsId` keeps the path-only hash for `faceIndex == 0` and mixes `h ^= (uint32_t)faceIndex * 0x9E3779B9u` for `faceIndex > 0`.

## Host Verification

Run `make test` after any ingest, typeset, or TTC utility change. The host suite compiles with `-Wall -Wextra -Werror` using POSIX shims in `test/port/`.
