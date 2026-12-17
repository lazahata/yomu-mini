#pragma once

// X4 Classic e-paper panel driver interface (1-bit B&W, single framebuffer).

#include <cstdint>

#include "../bus/EpdBus.h"

namespace freeink {

enum class RefreshMode : uint8_t { Full, Half, Fast };

struct PanelGeometry {
  uint16_t width;
  uint16_t height;
  uint16_t widthBytes;
  uint32_t bufferSize;
};

class PanelDriver {
 public:
  virtual ~PanelDriver() = default;

  virtual uint32_t spiHz() const = 0;
  virtual BusyPolarity busyPolarity() const = 0;
  virtual PanelGeometry geometry() const = 0;

  virtual void begin(EpdBus& bus) = 0;
  virtual void deepSleep(EpdBus& bus) = 0;
  virtual void display(EpdBus& bus, const uint8_t* fb, RefreshMode mode, bool turnOff) = 0;

  virtual void requestResync() {}
  virtual void setBackgroundHint(bool darkBackground) { (void)darkBackground; }
};

}  // namespace freeink
