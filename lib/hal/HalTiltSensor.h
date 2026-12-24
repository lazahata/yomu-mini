#pragma once

#include <cstdint>

// 6-axis portrait flick-and-return detector backed by the X4 Classic's QMI8658 IMU.
// Uses gyro LPF, angle integration, 3-axis dominance, return-stroke verification,
// and accelerometer shock rejection to suppress pickups, bumps, and knocks.
// Either direction is one event; the reader pages forward.
class HalTiltSensor {
 public:
  void begin();
  bool deepSleep();
  bool isAvailable() const { return _available; }

  // `enabled` is tilt page-turn on and not locked. The IMU sleeps outside the reader.
  void update(bool enabled, bool inReader);

  bool consumeFlick();
  bool hadActivity();
  void clearPendingEvents();

 private:
  enum class State : uint8_t {
    Idle = 0,
    OutStroke,
    WaitReturn,
    Cooldown,
  };

  struct ImuSample {
    int16_t ax;
    int16_t ay;
    int16_t az;
    int16_t gx;
    int16_t gy;
    int16_t gz;
  };

  bool wake();
  bool powerDown() const;
  bool readSample(ImuSample& out) const;
  void recordFailure();
  void resetGestureState();

  bool _available = false;
  uint8_t _addr = 0;

  bool _flickEvent = false;
  bool _hadActivity = false;
  bool _isAwake = false;
  State _state = State::Idle;
  uint8_t _consecutiveFailures = 0;

  // Slow zero-rate gyro bias estimate in 1/16 LSB units (auto-cancels chip offset).
  int32_t _biasGxQ4 = 0;
  int32_t _biasGyQ4 = 0;
  int32_t _biasGzQ4 = 0;

  int8_t _outDir = 0;
  int32_t _outAngleLsbMs = 0;
  int32_t _outPeakRateLsb = 0;
  int32_t _outSumAbsGx = 0;
  int32_t _outSumAbsGy = 0;
  int32_t _outSumAbsGz = 0;

  int32_t _retAngleLsbMs = 0;
  int32_t _retPeakRateLsb = 0;
  int32_t _retSumAbsGx = 0;
  int32_t _retSumAbsGy = 0;
  int32_t _retSumAbsGz = 0;

  unsigned long _strokeStartMs = 0;
  unsigned long _returnWaitStartMs = 0;
  unsigned long _lastFlickMs = 0;
  unsigned long _shockUntilMs = 0;
  unsigned long _wakeMs = 0;
  unsigned long _lastRetryMs = 0;
  unsigned long _lastSampleMs = 0;
  mutable unsigned long _lastPollMs = 0;

  static constexpr unsigned long POLL_INTERVAL_MS = 9;
  static constexpr unsigned long MAX_DT_MS = 120;
  static constexpr unsigned long MAX_OUT_STROKE_MS = 380;
  static constexpr unsigned long RETURN_WINDOW_MS = 480;
  static constexpr unsigned long SHOCK_LOCKOUT_MS = 220;
  static constexpr unsigned long COOLDOWN_MS = 350;
  static constexpr unsigned long WAKE_STABILIZE_MS = 300;
  static constexpr unsigned long POWER_RETRY_MS = 1000;
  static constexpr uint8_t MAX_CONSECUTIVE_FAILURES = 5;
};

extern HalTiltSensor halTiltSensor;
