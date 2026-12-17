#pragma once

#include <HalGPIO.h>

#include <cstdint>

class MappedInput {
 public:
  enum class Button : uint8_t { Back, Confirm, Left, Right, Up, Down };

  explicit MappedInput(HalGPIO& gpio) : gpio(gpio) {}

  void update();

  bool wasReleased(Button button) const;
  bool isAnyPressed() const { return gpio.isAnyPressed(); }

  // Call once from setup() after display.begin().
  static void installBusyWaitPoll();
  // Poll GPIO during blocking background work; returns true if any button is pressed or queued.
  static bool pollBusyTaps();

  void resetPendingPageTaps();

  // Taps queued during a blocking refresh (busy-wait poll). Does not consume.
  // Positive = net forward, negative = net back.
  int queuedPageDelta() const;

  // Net list/page delta from this frame's release edges plus taps drained during a blocking refresh.
  int consumeNavigationDelta();
  // Reader paging. Down/Right forward, Up/Left back. The power button no longer pages
  // (short press now toggles the gyroscope lock; see app/Power.h).
  int consumeReaderPageDelta();

 private:
  HalGPIO& gpio;
  uint8_t map(Button button) const;

  uint16_t consumePendingForwardTaps();
  uint16_t consumePendingBackTaps();
  static uint16_t consumePendingConfirmTaps();
  static uint16_t consumePendingCancelTaps();

  // Latched once per update() so any screen can check Confirm/Back release any
  // number of times this tick and get a consistent answer, including releases
  // that happened mid-blocking-refresh and were recovered via busyWaitPoll.
  bool confirmLatched = false;
  bool backLatched = false;

  // Hook has no instance, so tap counters are static (one MappedInput exists).
  static bool busyWaitPoll(int8_t busyPin, uint8_t busyLevel);
  static uint16_t pendingForwardTaps;
  static uint16_t pendingBackTaps;
  static uint16_t pendingConfirmTaps;
  static uint16_t pendingCancelTaps;
};
