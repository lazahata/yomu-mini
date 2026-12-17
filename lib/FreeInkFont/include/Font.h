#pragma once

#include <stdint.h>

namespace freeink {
namespace font {

struct GlyphBitmap {
  const uint8_t* pixels;  // w*h, 8-bit coverage (0 = transparent)
  uint16_t width;
  uint16_t height;
  int16_t xoff;           // left bearing from pen position
  int16_t yoff;           // top offset from baseline (negative = above)
  int16_t advance;
};

}  // namespace font
}  // namespace freeink
