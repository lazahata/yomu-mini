// From
// https://github.com/vroland/epdiy/blob/c61e9e923ce2418150d54f88cea5d196cdc40c54/src/epd_internals.h

#pragma once
#include <cstdint>

namespace fp4 {
constexpr int FRAC_BITS = 4;
constexpr int32_t HALF = 1 << (FRAC_BITS - 1);

/// Snap a 12.4/4.4 fixed-point value to the nearest integer pixel.
constexpr int toPixel(int32_t fp) { return static_cast<int>((fp + HALF) >> FRAC_BITS); }
}  // namespace fp4

#if defined(_MSC_VER)
#define EPD_PACKED_BEGIN __pragma(pack(push, 1))
#define EPD_PACKED_END __pragma(pack(pop))
#define EPD_PACKED_ATTR
#else
#define EPD_PACKED_BEGIN
#define EPD_PACKED_END
#define EPD_PACKED_ATTR __attribute__((packed))
#endif

typedef struct {
  uint8_t width;
  uint8_t height;
  uint16_t advanceX;  ///< 12.4 fixed-point pixels
  int16_t left;
  int16_t top;
  uint16_t dataLength;
  uint32_t dataOffset;
} EpdGlyph;

struct EpdFontGroup;  // Unused positional field placeholder in generated font tables.

typedef struct {
  uint32_t first;
  uint32_t last;
  uint32_t offset;
} EpdUnicodeInterval;

EPD_PACKED_BEGIN
typedef struct {
  uint16_t codepoint;
  uint8_t classId;
} EPD_PACKED_ATTR EpdKernClassEntry;
EPD_PACKED_END

EPD_PACKED_BEGIN
typedef struct {
  uint32_t pair;
  uint32_t ligatureCp;
} EPD_PACKED_ATTR EpdLigaturePair;
EPD_PACKED_END

typedef struct {
  const uint8_t* bitmap;
  const EpdGlyph* glyph;
  const EpdUnicodeInterval* intervals;
  uint32_t intervalCount;
  uint8_t advanceY;
  int ascender;
  int descender;
  bool is2Bit;
  const EpdFontGroup* groups;
  uint16_t groupCount;
  const uint16_t* glyphToGroup;
  const EpdKernClassEntry* kernLeftClasses;
  const EpdKernClassEntry* kernRightClasses;
  const int8_t* kernMatrix;
  uint16_t kernLeftEntryCount;
  uint16_t kernRightEntryCount;
  uint8_t kernLeftClassCount;
  uint8_t kernRightClassCount;
  const EpdLigaturePair* ligaturePairs;
  uint32_t ligaturePairCount;
} EpdFontData;
