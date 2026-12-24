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
  static bool hasPendingInput() {
    return (pendingRightTaps | pendingLeftTaps | pendingUpTaps | pendingDownTaps | pendingConfirmTaps |
            pendingCancelTaps) != 0;
  }

  void resetPendingPageTaps();

  // Taps queued during a blocking refresh (busy-wait poll). Does not consume.
  // Positive = net forward, negative = net back.
  int queuedPageDelta() const;

  // Net list/page delta from this frame's release edges plus taps drained during a blocking refresh.
  int consumeNavigationDelta();
  // Reader paging. Right forward, Left/Up/Down back. The power button no longer pages
  // (short press now toggles the gyroscope lock; see app/Power.h).
  int consumeReaderPageDelta();

 private:
  HalGPIO& gpio;
  uint8_t map(Button button) const;

  static uint16_t consumePending(uint16_t& counter);

  // Latched once per update() so any screen can check Confirm/Back release any
  // number of times this tick and get a consistent answer, including releases
  // that happened mid-blocking-refresh and were recovered via busyWaitPoll.
  bool confirmLatched = false;
  bool backLatched = false;

  // Hook has no instance, so tap counters are static (one MappedInput exists).
  static bool busyWaitPoll(int8_t busyPin, uint8_t busyLevel);
  static uint16_t pendingRightTaps;
  static uint16_t pendingLeftTaps;
  static uint16_t pendingUpTaps;
  static uint16_t pendingDownTaps;
  static uint16_t pendingConfirmTaps;
  static uint16_t pendingCancelTaps;
};
