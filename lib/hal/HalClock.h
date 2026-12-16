#pragma once

#include <cstddef>
#include <cstdint>

class HalClock;
extern HalClock halClock;  // Singleton

class HalClock {
  bool _available = false;
  mutable uint8_t _cachedHour = 0;
  mutable uint8_t _cachedMinute = 0;
  mutable bool _hasCachedTime = false;
  mutable unsigned long _lastPollMs = 0;

  static constexpr unsigned long CLOCK_POLL_MS = 10000;  // 10 seconds

 public:
  void begin();

  bool isAvailable() const { return _available; }

  // Get current hour (0-23) and minute (0-59) in UTC (RTC time).
  bool getTime(uint8_t& hour, uint8_t& minute) const;

  // Like getTime(), with a UTC offset applied. Offset encoding:
  // 48 = UTC+0, 0 = UTC-12, 104 = UTC+14, in 15-minute steps.
  bool getLocalTime(uint8_t& hour, uint8_t& minute, uint8_t utcOffsetQuarterHoursBiased = 48) const;

  // Format time into a caller-provided buffer.
  // 24h mode produces "HH:MM" (needs >=6 bytes); 12h mode produces "H:MM AM"/"HH:MM PM" (needs >=9 bytes).
  bool formatTime(char* buf, size_t bufSize, uint8_t utcOffsetQuarterHoursBiased = 48, bool use12Hour = false) const;

  // Set the RTC UTC wall clock (supplied by the file-manager browser page).
  bool setUtc(uint16_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t minute, uint8_t second);
};
