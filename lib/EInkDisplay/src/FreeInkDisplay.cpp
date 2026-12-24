#include "FreeInkDisplay.h"

#include <X4cPins.h>
#include <esp_heap_caps.h>

#include <cstdlib>
#include <cstring>

#include "driver/PanelDriver.h"
#include "driver/Ssd1677Driver.h"
#include "driver/Uc8179Driver.h"
#include "driver/Uc8279X4Driver.h"

namespace freeink {
namespace {

RefreshMode toInternal(FreeInkDisplay::RefreshMode m) {
  switch (m) {
    case FreeInkDisplay::FULL_REFRESH:
      return RefreshMode::Full;
    case FreeInkDisplay::HALF_REFRESH:
      return RefreshMode::Half;
    default:
      return RefreshMode::Fast;
  }
}

void invertBytes(uint8_t* buffer, const uint32_t size) {
  if (!buffer) return;
  uint32_t i = 0;
  if ((reinterpret_cast<uintptr_t>(buffer) & 3u) == 0) {
    auto* words = reinterpret_cast<uint32_t*>(buffer);
    const uint32_t nWords = size / 4;
    for (uint32_t w = 0; w < nWords; ++w) {
      words[w] = ~words[w];
    }
    i = nWords * 4;
  }
  for (; i < size; ++i) {
    buffer[i] = static_cast<uint8_t>(~buffer[i]);
  }
}

}  // namespace

void FreeInkDisplay::selectDriver() {
  switch (x4c::displayController()) {
    case x4c::DisplayController::Uc8179:
      _driver = &uc8179Driver();
      break;
    case x4c::DisplayController::Uc8279:
      _driver = &uc8279X4Driver();
      break;
    case x4c::DisplayController::Ssd1677:
    default:
      _driver = &ssd1677Driver();
      break;
  }
  if (_driver) _driver->setBackgroundHint(_inverted);
}

uint8_t* FreeInkDisplay::allocFrameBufferStorage() const {
  // Keep the 1-bit framebuffer in internal DMA-capable DRAM (48 KB) so bit-level
  // Gfx painting avoids PSRAM latency and SPI GDMA can stream it directly.
  uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(_bufferSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
  if (buf) return buf;
  return static_cast<uint8_t*>(malloc(_bufferSize));
}

void FreeInkDisplay::begin() {
  selectDriver();

  const EpdPins pins{x4c::kEpdSclk, x4c::kEpdMosi, x4c::kEpdCs, x4c::kEpdDc, x4c::kEpdRst, x4c::kEpdBusy};
  _bus.begin(pins, _driver->spiHz(), _driver->busyPolarity());

  const PanelGeometry geom = _driver->geometry();
  _displayWidth = geom.width;
  _displayHeight = geom.height;
  _displayWidthBytes = geom.widthBytes;
  _bufferSize = geom.bufferSize;

  if (!_frameBuffer) {
    _frameBuffer = allocFrameBufferStorage();
  }
  if (_frameBuffer) {
    memset(_frameBuffer, 0xFF, _bufferSize);
  }

  _driver->begin(_bus);
}

void FreeInkDisplay::clearScreen(uint8_t color) const {
  if (_frameBuffer) memset(_frameBuffer, color, _bufferSize);
}

void FreeInkDisplay::setInverted(const bool inverted) {
  if (_inverted == inverted) return;
  _inverted = inverted;
  _inversionDirty = true;
  if (_driver) _driver->setBackgroundHint(inverted);
}

void FreeInkDisplay::displayBuffer(RefreshMode mode, bool turnOffScreen) {
  if (!_frameBuffer || !_driver) {
    _bus.setBusyWaitWork(nullptr, nullptr);
    return;
  }
  if (_inversionDirty && mode == FAST_REFRESH) {
    mode = HALF_REFRESH;
  }
  if (_inverted) invertBytes(_frameBuffer, _bufferSize);
  _driver->display(_bus, _frameBuffer, toInternal(mode), turnOffScreen);
  if (_inverted) invertBytes(_frameBuffer, _bufferSize);
  _bus.setBusyWaitWork(nullptr, nullptr);
  _inversionDirty = false;
}

void FreeInkDisplay::requestResync() {
  if (_driver) _driver->requestResync();
}

void FreeInkDisplay::deepSleep() {
  if (_driver) _driver->deepSleep(_bus);
}

}  // namespace freeink
