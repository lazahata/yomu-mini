#pragma once

#include <cstdint>

class HalGPIO;

class HalPowerManager;
extern HalPowerManager powerManager;  // Singleton

class HalPowerManager {
  int normalFreq = 0;  // MHz
  bool isLowPower = false;
  uint8_t lockCount = 0;

  mutable uint16_t _batteryCachedPercent = 0;
  mutable bool _batteryHasSample = false;
  mutable unsigned long _batteryLastPollMs = 0;

 public:
  // Octal PSRAM requires >= 80 MHz CPU/APB clock.
  static constexpr int LOW_POWER_FREQ = 80;                    // MHz
  static constexpr unsigned long IDLE_POWER_SAVING_MS = 3000;  // ms
  static constexpr unsigned long BATTERY_POLL_MS = 1500;       // ms

  void begin();
  void setPowerSaving(bool enabled);
  void startDeepSleep(HalGPIO& gpio) const;
  uint16_t getBatteryPercentage() const;

  class Lock {
    friend class HalPowerManager;

   public:
    explicit Lock();
    ~Lock();

    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    Lock(Lock&&) = delete;
    Lock& operator=(Lock&&) = delete;
  };
};
