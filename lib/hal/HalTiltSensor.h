#pragma once

#include <cstdint>

namespace PanelOrientation {
enum Value : uint8_t { PORTRAIT = 0, LANDSCAPE_CW = 1, INVERTED = 2, LANDSCAPE_CCW = 3 };
}

namespace TiltPageTurn {
enum Value : uint8_t { TILT_OFF = 0, TILT_NORMAL = 1, TILT_INVERTED = 2 };
}

class HalTiltSensor;
extern HalTiltSensor halTiltSensor;  // Singleton

class HalTiltSensor {
  bool _available = false;
  uint8_t _addr = 0;

  bool _tiltForwardEvent = false;
  bool _tiltBackEvent = false;
  bool _hadActivity = false;
  bool _inTilt = false;
  bool _isAwake = false;
  unsigned long _initMs = 0;
  unsigned long _lastTiltMs = 0;
  unsigned long _wakeMs = 0;
  unsigned long _lastFailMs = 0;
  uint8_t _consecutiveFailures = 0;

  static constexpr float RATE_THRESHOLD_DPS = 150.0f;
  static constexpr float NEUTRAL_RATE_DPS = 50.0f;
  static constexpr unsigned long COOLDOWN_MS = 1000;
  static constexpr unsigned long POLL_INTERVAL_MS = 50;
  static constexpr unsigned long WAKE_STABILIZE_MS = 300;
  static constexpr unsigned long RETRY_BACKOFF_MS = 2000;
  static constexpr uint8_t MAX_CONSECUTIVE_FAILURES = 5;

  mutable unsigned long _lastPollMs = 0;

  bool powerDown() const;
  bool readGyro(float& gx, float& gy, float& gz) const;
  void recordFailure();

 public:
  void begin();
  bool wake();
  bool deepSleep();

  bool isAvailable() const { return _available; }

  void update(uint8_t mode, uint8_t orientation, bool inReader);

  bool wasTiltedForward();
  bool wasTiltedBack();
  bool hadActivity();
  void clearPendingEvents();
};
