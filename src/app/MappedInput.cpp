#include "app/MappedInput.h"

#include <HalDisplay.h>
#include <HalTiltSensor.h>

#include "app/Power.h"
#include "app/Settings.h"

uint16_t MappedInput::pendingForwardTaps = 0;
uint16_t MappedInput::pendingBackTaps = 0;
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
  confirmLatched = gpio.wasReleased(HalGPIO::BTN_CONFIRM) || consumePendingConfirmTaps() > 0;
  backLatched = gpio.wasReleased(HalGPIO::BTN_BACK) || consumePendingCancelTaps() > 0;
}

// Catch release edges the main loop misses during blocking refresh or background work.
bool MappedInput::pollBusyTaps() {
  ::gpio.update();
  power::pollForHold(::gpio);
  if (::gpio.wasReleased(HalGPIO::BTN_DOWN) || ::gpio.wasReleased(HalGPIO::BTN_RIGHT)) {
    ++pendingForwardTaps;
  }
  if (::gpio.wasReleased(HalGPIO::BTN_LEFT) || ::gpio.wasReleased(HalGPIO::BTN_UP)) {
    ++pendingBackTaps;
  }
  if (::gpio.wasReleased(HalGPIO::BTN_CONFIRM)) {
    ++pendingConfirmTaps;
  }
  if (::gpio.wasReleased(HalGPIO::BTN_BACK)) {
    ++pendingCancelTaps;
  }
  return pendingForwardTaps > 0 || pendingBackTaps > 0 || pendingConfirmTaps > 0 || pendingCancelTaps > 0 ||
         ::gpio.isAnyPressed();
}

bool MappedInput::busyWaitPoll(int8_t /*busyPin*/, uint8_t /*busyLevel*/) {
  (void)pollBusyTaps();
  return false;  // let the driver still run its normal fallback delay
}

void MappedInput::installBusyWaitPoll() { display.setBusyWaitSliceHook(&MappedInput::busyWaitPoll); }

uint16_t MappedInput::consumePendingForwardTaps() {
  const uint16_t n = pendingForwardTaps;
  pendingForwardTaps = 0;
  return n;
}

uint16_t MappedInput::consumePendingBackTaps() {
  const uint16_t n = pendingBackTaps;
  pendingBackTaps = 0;
  return n;
}

uint16_t MappedInput::consumePendingConfirmTaps() {
  const uint16_t n = pendingConfirmTaps;
  pendingConfirmTaps = 0;
  return n;
}

uint16_t MappedInput::consumePendingCancelTaps() {
  const uint16_t n = pendingCancelTaps;
  pendingCancelTaps = 0;
  return n;
}

void MappedInput::resetPendingPageTaps() {
  pendingForwardTaps = 0;
  pendingBackTaps = 0;
  pendingConfirmTaps = 0;
  pendingCancelTaps = 0;
}

int MappedInput::queuedPageDelta() const {
  return static_cast<int>(pendingForwardTaps) - static_cast<int>(pendingBackTaps);
}

int MappedInput::consumeNavigationDelta() {
  int delta = 0;
  if (wasReleased(Button::Right) || wasReleased(Button::Down)) {
    ++delta;
  }
  if (wasReleased(Button::Left) || wasReleased(Button::Up)) {
    --delta;
  }
  delta += static_cast<int>(consumePendingForwardTaps());
  delta -= static_cast<int>(consumePendingBackTaps());
  return delta;
}

int MappedInput::consumeReaderPageDelta() {
  int delta = 0;
  if (wasReleased(Button::Right) || wasReleased(Button::Down)) {
    ++delta;
  }
  if (wasReleased(Button::Left) || wasReleased(Button::Up)) {
    --delta;
  }
  // Flick gesture pages forward only, regardless of flick direction.
  if (settings.tiltPageTurn && (halTiltSensor.wasTiltedForward() || halTiltSensor.wasTiltedBack())) {
    ++delta;
  }
  delta += static_cast<int>(consumePendingForwardTaps());
  delta -= static_cast<int>(consumePendingBackTaps());
  return delta;
}
