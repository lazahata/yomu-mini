#include "app/MappedInput.h"

#include <HalDisplay.h>
#include <HalTiltSensor.h>

#include "app/Power.h"
#include "app/Settings.h"

uint16_t MappedInput::pendingRightTaps = 0;
uint16_t MappedInput::pendingLeftTaps = 0;
uint16_t MappedInput::pendingUpTaps = 0;
uint16_t MappedInput::pendingDownTaps = 0;
uint16_t MappedInput::pendingConfirmTaps = 0;
uint16_t MappedInput::pendingCancelTaps = 0;

uint8_t MappedInput::map(const Button button) const {
  switch (button) {
    case Button::Back:
      return HalGPIO::BTN_BACK;
    case Button::Confirm:
      return HalGPIO::BTN_CONFIRM;
    case Button::Left:
      return HalGPIO::BTN_LEFT;
    case Button::Right:
      return HalGPIO::BTN_RIGHT;
    case Button::Up:
      return HalGPIO::BTN_UP;
    case Button::Down:
      return HalGPIO::BTN_DOWN;
  }
  return HalGPIO::BTN_CONFIRM;
}

bool MappedInput::wasReleased(const Button button) const {
  if (button == Button::Confirm) return confirmLatched;
  if (button == Button::Back) return backLatched;
  return gpio.wasReleased(map(button));
}

void MappedInput::update() {
  gpio.update();
  confirmLatched = gpio.wasReleased(HalGPIO::BTN_CONFIRM) || consumePending(pendingConfirmTaps) > 0;
  backLatched = gpio.wasReleased(HalGPIO::BTN_BACK) || consumePending(pendingCancelTaps) > 0;
}

// Catch release edges the main loop misses during blocking refresh or background work.
bool MappedInput::pollBusyTaps() {
  ::gpio.update();
  power::pollForHold(::gpio);
  if (::gpio.wasReleased(HalGPIO::BTN_RIGHT)) {
    ++pendingRightTaps;
  }
  if (::gpio.wasReleased(HalGPIO::BTN_LEFT)) {
    ++pendingLeftTaps;
  }
  if (::gpio.wasReleased(HalGPIO::BTN_UP)) {
    ++pendingUpTaps;
  }
  if (::gpio.wasReleased(HalGPIO::BTN_DOWN)) {
    ++pendingDownTaps;
  }
  if (::gpio.wasReleased(HalGPIO::BTN_CONFIRM)) {
    ++pendingConfirmTaps;
  }
  if (::gpio.wasReleased(HalGPIO::BTN_BACK)) {
    ++pendingCancelTaps;
  }
  return pendingRightTaps > 0 || pendingLeftTaps > 0 || pendingUpTaps > 0 || pendingDownTaps > 0 ||
         pendingConfirmTaps > 0 || pendingCancelTaps > 0 || ::gpio.isAnyPressed();
}

bool MappedInput::busyWaitPoll(int8_t /*busyPin*/, uint8_t /*busyLevel*/) {
  (void)pollBusyTaps();
  return false;  // let the driver still run its normal fallback delay
}

void MappedInput::installBusyWaitPoll() { display.setBusyWaitSliceHook(&MappedInput::busyWaitPoll); }

uint16_t MappedInput::consumePending(uint16_t& counter) {
  const uint16_t n = counter;
  counter = 0;
  return n;
}

void MappedInput::resetPendingPageTaps() {
  pendingRightTaps = 0;
  pendingLeftTaps = 0;
  pendingUpTaps = 0;
  pendingDownTaps = 0;
  pendingConfirmTaps = 0;
  pendingCancelTaps = 0;
}

int MappedInput::queuedPageDelta() const {
  return static_cast<int>(pendingRightTaps) - static_cast<int>(pendingLeftTaps + pendingUpTaps + pendingDownTaps);
}

int MappedInput::consumeNavigationDelta() {
  int delta = 0;
  if (wasReleased(Button::Right) || wasReleased(Button::Down)) {
    ++delta;
  }
  if (wasReleased(Button::Left) || wasReleased(Button::Up)) {
    --delta;
  }
  delta += static_cast<int>(consumePending(pendingRightTaps) + consumePending(pendingDownTaps));
  delta -= static_cast<int>(consumePending(pendingLeftTaps) + consumePending(pendingUpTaps));
  return delta;
}

int MappedInput::consumeReaderPageDelta() {
  int delta = 0;
  if (wasReleased(Button::Right)) {
    ++delta;
  }
  if (wasReleased(Button::Left) || wasReleased(Button::Up) || wasReleased(Button::Down)) {
    --delta;
  }
  // Flick gesture pages forward only, regardless of flick direction.
  if (settings.tiltPageTurn && (halTiltSensor.wasTiltedForward() || halTiltSensor.wasTiltedBack())) {
    ++delta;
  }
  delta += static_cast<int>(consumePending(pendingRightTaps));
  delta -= static_cast<int>(consumePending(pendingLeftTaps) + consumePending(pendingUpTaps) +
                            consumePending(pendingDownTaps));
  return delta;
}
