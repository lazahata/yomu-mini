#pragma once

#include <Gfx.h>
#include <ReadFace.h>
#include <Utf8.h>

#include "ui/fontIds.h"

// Shared list-screen drawing. Menu screens (Home, Settings) use a wider inset;
// file/chapter lists use the full-width row.
namespace ui {

inline int wrapIndex(const int index, const int delta, const int count) {
  if (count <= 0) {
    return 0;
  }
  return ((index + delta) % count + count) % count;
}

inline bool applyDelta(int& index, const int delta, const int count) {
  if (delta == 0 || count <= 0) {
    return false;
  }
  index = wrapIndex(index, delta, count);
  return true;
}

inline void followWindow(int& window, const int index, const int rows) {
  if (rows <= 0) {
    window = 0;
    return;
  }
  if (index < window) {
    window = index;
  } else if (index >= window + rows) {
    window = index - rows + 1;
  }
}

inline void drawMenuRow(Gfx& gfx, const int y, const int rowH, const char* label, const bool selected) {
  if (selected) {
    gfx.fillRect(24, y - 4, gfx.width() - 48, rowH, true);
    gfx.drawText(FONT_UI, 40, y, label, false);
  } else {
    gfx.drawText(FONT_UI, 40, y, label, true);
  }
}

inline void drawRow(Gfx& gfx, const int y, const int rowH, const char* label, const bool selected,
                    ReadFace* cjk = nullptr) {
  if (selected) {
    gfx.fillRect(8, y - 2, gfx.width() - 16, rowH, true);
  }
  if (cjk) {
    cjk->drawUtf8(gfx, FONT_UI, 16, y, label, !selected, gfx.width() - 16);
  } else {
    gfx.drawText(FONT_UI, 16, y, label, !selected);
  }
}

inline void collectCjkGlyphs(const Gfx& gfx, const ReadFace& cjk, const char* text, uint16_t* ids, uint16_t& count,
                             const uint16_t cap) {
  const EpdFont* ui = gfx.font(FONT_UI);
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
  uint32_t cp = 0;
  while ((cp = utf8NextCodepoint(&p)) && count < cap) {
    if (ui && ui->hasCodepoint(cp)) {
      continue;
    }
    const uint16_t id = cjk.glyphId(cp);
    if (id != 0xFFFF) {
      ids[count++] = id;
    }
  }
}

}  // namespace ui
