#pragma once

#include <cstdint>

class HalGPIO {
  uint8_t _currentState = 0;
  uint8_t _lastState = 0;
  uint8_t _pressedEvents = 0;
  uint8_t _releasedEvents = 0;
  unsigned long _lastDebounceMs = 0;
  unsigned long _pressStartMs = 0;
  unsigned long _pressFinishMs = 0;
  unsigned long _powerPressStartMs = 0;
  unsigned long _powerPressFinishMs = 0;
  bool lastUsbConnected = false;
  bool usbStateChanged = false;

  uint8_t readRawState() const;

 public:
  HalGPIO() = default;

  // X4 Classic maps side-left to Up (previous) and side-right to Down (next),
  // plus the four bottom keys.
  bool hasEdgeSideButtons() const { return false; }

  // Latches GPIO1 peripheral rail, probes display controller, configures buttons & STAT.
  void begin();

  void update();
  bool isPressed(uint8_t buttonIndex) const { return (_currentState & (1u << buttonIndex)) != 0; }
  bool wasPressed(uint8_t buttonIndex) const { return (_pressedEvents & (1u << buttonIndex)) != 0; }
  bool wasAnyPressed() const { return _pressedEvents != 0; }
  bool wasReleased(uint8_t buttonIndex) const { return (_releasedEvents & (1u << buttonIndex)) != 0; }
  bool wasAnyReleased() const { return _releasedEvents != 0; }
  unsigned long getHeldTime() const;
  unsigned long getPowerButtonHeldTime() const;

  bool verifyPowerButtonWakeup(uint16_t requiredDurationMs, bool shortPressAllowed);
  bool isUsbConnected() const;
  bool wasUsbStateChanged() const { return usbStateChanged; }

  enum class WakeupReason { PowerButton, AfterFlash, AfterUSBPower, Other };
  WakeupReason getWakeupReason() const;

  static constexpr uint8_t BTN_BACK = 0;
  static constexpr uint8_t BTN_CONFIRM = 1;
  static constexpr uint8_t BTN_LEFT = 2;
  static constexpr uint8_t BTN_RIGHT = 3;
  static constexpr uint8_t BTN_UP = 4;
  static constexpr uint8_t BTN_DOWN = 5;
  static constexpr uint8_t BTN_POWER = 6;
};

extern HalGPIO gpio;
