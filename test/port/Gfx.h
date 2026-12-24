#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

struct HalDisplay {
  enum RefreshMode {
    FULL_REFRESH = 0,
    HALF_REFRESH = 1,
    FAST_REFRESH = 2,
  };
};

// Host test double for Gfx matching the X4 Classic 90°-CW portrait mapping:
// logical (x, y) in [0, logicalWidth) x [0, logicalHeight) maps to
// panel (phyX = y, phyY = panelHeight - 1 - x), 1-bit MSB-first, 1 = white, 0 = black.
class Gfx {
 public:
  Gfx(int logicalW = 480, int logicalH = 800)
      : logicalWidth(logicalW),
        logicalHeight(logicalH),
        panelWidth(static_cast<uint16_t>(logicalH)),
        panelHeight(static_cast<uint16_t>(logicalW)),
        panelWidthBytes(static_cast<uint16_t>((logicalH + 7) / 8)),
        buf(static_cast<size_t>(panelWidthBytes) * panelHeight, 0xFF) {}

  int width() const { return logicalWidth; }
  int height() const { return logicalHeight; }
  uint16_t stride() const { return panelWidthBytes; }
  int fbWidth() const { return panelWidth; }
  int fbHeight() const { return panelHeight; }
  uint8_t* frameBuffer() const { return const_cast<uint8_t*>(buf.data()); }

  void clear(bool black = false) { std::memset(buf.data(), black ? 0x00 : 0xFF, buf.size()); }

  void drawPixel(int x, int y, bool black) {
    if (x < 0 || x >= logicalWidth || y < 0 || y >= logicalHeight) {
      return;
    }
    const int phyX = y;
    const int phyY = static_cast<int>(panelHeight) - 1 - x;
    uint8_t& byte = buf[static_cast<size_t>(phyY) * panelWidthBytes + static_cast<size_t>(phyX >> 3)];
    const uint8_t bit = static_cast<uint8_t>(0x80u >> (phyX & 7));
    if (black) {
      byte &= static_cast<uint8_t>(~bit);
    } else {
      byte |= bit;
    }
  }

  void fillRect(int x, int y, int w, int h, bool black) {
    for (int yy = y; yy < y + h; ++yy) {
      for (int xx = x; xx < x + w; ++xx) {
        drawPixel(xx, yy, black);
      }
    }
  }

  void present(HalDisplay::RefreshMode mode = HalDisplay::FAST_REFRESH) {
    ++presentCount;
    lastRefreshMode = mode;
  }

  int presentCount = 0;
  HalDisplay::RefreshMode lastRefreshMode = HalDisplay::FAST_REFRESH;

  bool isBlack(int x, int y) const {
    if (x < 0 || x >= logicalWidth || y < 0 || y >= logicalHeight) {
      return false;
    }
    const int phyX = y;
    const int phyY = static_cast<int>(panelHeight) - 1 - x;
    const uint8_t byte = buf[static_cast<size_t>(phyY) * panelWidthBytes + static_cast<size_t>(phyX >> 3)];
    const uint8_t bit = static_cast<uint8_t>(0x80u >> (phyX & 7));
    return (byte & bit) == 0;
  }

  size_t countBlackPixels() const {
    size_t count = 0;
    for (int y = 0; y < logicalHeight; ++y) {
      for (int x = 0; x < logicalWidth; ++x) {
        if (isBlack(x, y)) {
          ++count;
        }
      }
    }
    return count;
  }

 private:
  int logicalWidth;
  int logicalHeight;
  uint16_t panelWidth;
  uint16_t panelHeight;
  uint16_t panelWidthBytes;
  std::vector<uint8_t> buf;
};
