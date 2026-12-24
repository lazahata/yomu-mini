#pragma once

// Single-buffer 1-bit B&W e-paper display facade for X4 Classic.

#include <cstdint>

#include "../src/bus/EpdBus.h"

namespace freeink {

class PanelDriver;

class FreeInkDisplay {
 public:
  enum RefreshMode {
    FULL_REFRESH,
    HALF_REFRESH,
    FAST_REFRESH,
  };

  FreeInkDisplay() = default;
  ~FreeInkDisplay() = default;

  void begin();
  void clearScreen(uint8_t color = 0xFF) const;
  void displayBuffer(RefreshMode mode = FAST_REFRESH, bool turnOffScreen = false);
  void setInverted(bool inverted);
  void requestResync();
  void deepSleep();

  void setBusyWaitSliceHook(bool (*sliceHook)(int8_t busyPin, uint8_t busyLevel)) {
    _bus.setBusyWaitSliceHook(sliceHook);
  }
  void setBusyWaitWork(EpdBus::BusyWaitWork work, void* ctx) { _bus.setBusyWaitWork(work, ctx); }

  uint8_t* getFrameBuffer() const { return _frameBuffer; }
  uint16_t getDisplayWidth() const { return _displayWidth; }
  uint16_t getDisplayHeight() const { return _displayHeight; }
  uint16_t getDisplayWidthBytes() const { return _displayWidthBytes; }

 private:
  void selectDriver();
  uint8_t* allocFrameBufferStorage() const;

  EpdBus _bus;
  PanelDriver* _driver = nullptr;
  uint8_t* _frameBuffer = nullptr;

  uint16_t _displayWidth = 800;
  uint16_t _displayHeight = 480;
  uint16_t _displayWidthBytes = 100;
  uint32_t _bufferSize = 48000;

  bool _inverted = false;
  bool _inversionDirty = false;
};

}  // namespace freeink
