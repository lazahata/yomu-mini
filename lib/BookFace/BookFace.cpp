#include "BookFace.h"

#include <Gfx.h>
#include <Memory.h>
#include <Utf8.h>

#include <cstdio>

namespace {

void encodeUtf8Cp(const uint32_t cp, char out[5]) {
  if (cp < 0x80) {
    out[0] = static_cast<char>(cp);
    out[1] = '\0';
  } else if (cp < 0x800) {
    out[0] = static_cast<char>(0xC0u | (cp >> 6));
    out[1] = static_cast<char>(0x80u | (cp & 0x3Fu));
    out[2] = '\0';
  } else if (cp < 0x10000) {
    out[0] = static_cast<char>(0xE0u | (cp >> 12));
    out[1] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
    out[2] = static_cast<char>(0x80u | (cp & 0x3Fu));
    out[3] = '\0';
  } else if (cp <= 0x10FFFF) {
    out[0] = static_cast<char>(0xF0u | (cp >> 18));
    out[1] = static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = static_cast<char>(0x80u | (cp & 0x3Fu));
    out[4] = '\0';
  } else {
    out[0] = '\0';
  }
}

}  // namespace

bool BookFace::load(const char* path, const uint32_t lruMaxBytes, const bool wantRuby, const int faceIndex,
                    const uint8_t emPx) {
  close();
  if (!path || path[0] == '\0') {
    error = "font missing";
    return false;
  }
  snprintf(key, sizeof(key), "%s", path);
  faceIdx = faceIndex > 0 ? faceIndex : 0;
  raster = makeUniqueNoThrow<ReadFace>();
  if (!raster) {
    error = "out of memory";
    return false;
  }
  if (!raster->load(path, lruMaxBytes, wantRuby, faceIdx, emPx)) {
    error = raster->lastError();
    raster.reset();
    return false;
  }
  return true;
}

void BookFace::close() {
  raster.reset();
  key[0] = '\0';
  faceIdx = 0;
  error = "not loaded";
}

void BookFace::releaseMaps() {
  if (raster) {
    raster->releaseMaps();
  }
}

bool BookFace::restoreMaps() {
  return raster && raster->restoreMaps();
}

void BookFace::releaseFile() {
  if (raster) {
    raster->releaseFile();
  }
}

bool BookFace::reopenFile() {
  return raster && raster->reopenFile();
}

uint8_t BookFace::emPx() const {
  return raster ? raster->emPx() : 0;
}

uint8_t BookFace::rubyEmPx() const {
  return raster ? raster->rubyEmPx() : 0;
}

uint16_t BookFace::glyphId(const uint32_t cp) const {
  return raster ? raster->glyphId(cp) : 0xFFFF;
}

uint16_t BookFace::vertGlyphId(const uint16_t gid) const {
  return raster ? raster->vertGlyphId(gid) : gid;
}

void BookFace::prewarm(const uint16_t* bodyIds, const uint16_t count, const bool ruby) {
  if (raster) {
    raster->prewarm(bodyIds, count, ruby);
  }
}

void BookFace::setSdReads(const bool allow) {
  if (raster) {
    raster->setSdReads(allow);
  }
}

bool BookFace::probe(const uint16_t bodyId, const bool ruby, SlotProbe& out) const {
  if (raster) {
    return raster->probe(bodyId, ruby, out);
  }
  out = {};
  return false;
}

BookFace::CacheStats BookFace::cacheStats() const {
  return raster ? raster->cacheStats() : CacheStats{};
}

int16_t BookFace::advancePx(const uint32_t cp, const int px) {
  return raster ? raster->advancePx(cp, px) : 0;
}

bool BookFace::blit(Gfx& gfx, const int x, const int y, const uint16_t bodyId, const bool ruby, const bool rotate90) {
  return raster && raster->blit(gfx, x, y, bodyId, ruby, rotate90);
}

bool BookFace::blitCell(Gfx& gfx, const int x, const int y, const int cellW, const int cellH, const uint16_t bodyId,
                        const int px, const bool vertical, const bool bold, const bool rotate90, const bool yakumono) {
  return raster && raster->blitCell(gfx, x, y, cellW, cellH, bodyId, px, vertical, bold, rotate90, yakumono);
}

bool BookFace::blitBox(Gfx& gfx, const int x, const int y, const uint16_t bodyId, const int size) {
  return raster && raster->blitBox(gfx, x, y, bodyId, size);
}

int BookFace::drawUtf8(Gfx& gfx, const int fontId, const int x, const int y, const char* text, const bool black,
                       const int maxX) {
  if (raster) {
    return raster->drawUtf8(gfx, fontId, x, y, text, black, maxX);
  }
  if (!text || text[0] == '\0') {
    return 0;
  }
  if (maxX <= 0) {
    gfx.drawText(fontId, x, y, text, black);
    return gfx.textWidth(fontId, text);
  }
  const EpdFontFamily* family = gfx.font(fontId);
  int cursorX = x;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
  uint32_t cp = 0;
  while ((cp = utf8NextCodepoint(&p))) {
    if (utf8IsCombiningMark(cp)) {
      continue;
    }
    int est = 0;
    if (family && family->hasCodepoint(cp)) {
      const EpdGlyph* g = family->getGlyph(cp);
      est = g ? fp4::toPixel(g->advanceX) : 0;
    } else {
      char u8[5];
      encodeUtf8Cp(cp, u8);
      est = gfx.textWidth(fontId, u8);
    }
    if (est > 0 && cursorX + est > maxX) {
      break;
    }
    const int adv = gfx.drawCodepoint(fontId, cursorX, y, cp, black);
    if (adv <= 0) {
      continue;
    }
    cursorX += adv;
    if (cursorX >= maxX) {
      break;
    }
  }
  return cursorX - x;
}

void BookFace::metricsId(char* out, const size_t outSize) const {
  if (!out || outSize < 9) {
    return;
  }
  uint32_t h = 2166136261u;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(key); *p; ++p) {
    h ^= *p;
    h *= 16777619u;
  }
  if (faceIdx > 0) {
    h ^= static_cast<uint32_t>(faceIdx) * 0x9E3779B9u;
  }
  snprintf(out, outSize, "%08lx", static_cast<unsigned long>(h));
}
