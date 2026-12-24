#pragma once
#include <EInkDisplay.h>

class HalDisplay {
 public:
  HalDisplay() = default;
  ~HalDisplay() = default;

  enum RefreshMode {
    FULL_REFRESH,
    HALF_REFRESH,
    FAST_REFRESH,
  };

  using BusyWaitWork = void (*)(void* ctx);

  void begin();
  void clearScreen(uint8_t color = 0xFF) const;
  void displayBuffer(RefreshMode mode = RefreshMode::FAST_REFRESH, bool turnOffScreen = false);
  void setBusyWaitSliceHook(bool (*sliceHook)(int8_t busyPin, uint8_t busyLevel));
  void setBusyWaitWork(BusyWaitWork work, void* ctx);
  void setInverted(bool inverted);
  void deepSleep();

  uint8_t* getFrameBuffer() const;
  uint16_t getDisplayWidth() const;
  uint16_t getDisplayHeight() const;
  uint16_t getDisplayWidthBytes() const;

 private:
  EInkDisplay einkDisplay;
};

extern HalDisplay display;
