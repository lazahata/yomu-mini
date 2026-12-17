#pragma once

// SSD1677 panel driver — Xteink X4 Classic (800x480 1-bit B&W, active-HIGH BUSY).

#include "PanelDriver.h"

namespace freeink {

class Ssd1677Driver : public PanelDriver {
 public:
  Ssd1677Driver();

  uint32_t spiHz() const override;
  BusyPolarity busyPolarity() const override { return BusyPolarity::ActiveHigh; }
  PanelGeometry geometry() const override;

  void begin(EpdBus& bus) override;
  void deepSleep(EpdBus& bus) override;
  void display(EpdBus& bus, const uint8_t* fb, RefreshMode mode, bool turnOff) override;
  void setBackgroundHint(bool darkBackground) override { _darkBackground = darkBackground; }

 private:
  void initController(EpdBus& bus);
  void setRamArea(EpdBus& bus, uint16_t x, uint16_t y, uint16_t w, uint16_t h);
  void writeRam(EpdBus& bus, uint8_t ramCmd, const uint8_t* data, uint32_t size);
  void writeRamInverted(EpdBus& bus, uint8_t ramCmd, const uint8_t* data, uint32_t size);
  void refresh(EpdBus& bus, RefreshMode mode, bool turnOff);
  void powerOffController(EpdBus& bus);

  uint16_t _w;
  uint16_t _h;
  uint16_t _wb;
  uint32_t _bufferSize;
  bool _isScreenOn = false;
  bool _darkBackground = false;
  bool _pendingPowerOff = false;
  bool _needsInitialFull = false;
};

PanelDriver& ssd1677Driver();

}  // namespace freeink
