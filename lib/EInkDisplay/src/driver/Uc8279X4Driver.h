#pragma once

// UC8279 panel driver — Xteink X4 (800x480 1-bit B&W, 120-gate offset, active-LOW BUSY_N).

#include "PanelDriver.h"

namespace freeink {

class Uc8279X4Driver : public PanelDriver {
 public:
  Uc8279X4Driver();

  uint32_t spiHz() const override;
  BusyPolarity busyPolarity() const override { return BusyPolarity::UcIdleHigh; }
  PanelGeometry geometry() const override;

  void begin(EpdBus& bus) override;
  void deepSleep(EpdBus& bus) override;
  void display(EpdBus& bus, const uint8_t* fb, RefreshMode mode, bool turnOff) override;

  void requestResync() override { _needFullClear = true; }
  void setBackgroundHint(bool darkBackground) override { _darkBackground = darkBackground; }

 private:
  void initController(EpdBus& bus);
  void streamPlane(EpdBus& bus, uint8_t ramCmd, const uint8_t* fb, bool invert = false);
  void powerOnIfNeeded(EpdBus& bus, const char* tag);

  uint16_t _w;
  uint16_t _h;
  uint16_t _wb;
  uint16_t _tresH;
  uint32_t _bufferSize;

  bool _isScreenOn = false;
  bool _darkBackground = false;
  bool _needFullClear = true;
  bool _oldPlaneValid = false;
};

PanelDriver& uc8279X4Driver();

}  // namespace freeink
