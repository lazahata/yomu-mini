#include "HalClock.h"

#include <HalTime.h>
#include <Logging.h>

#include <cstdio>

#include "X4cI2c.h"
#include "X4cPins.h"

HalClock halClock;  // Singleton instance

namespace {

// BM8563 / PCF8563 register map.
constexpr uint8_t kRegControlStatus1 = 0x00;
constexpr uint8_t kRegTime = 0x02;  // seconds, minutes, hours, days, weekdays, months, years
constexpr uint8_t kRegClkout = 0x0D;
constexpr uint8_t kClkoutDisabled = 0x00;
constexpr uint8_t kVlFlag = 0x80;  // seconds bit7: oscillator stopped / voltage low

bool isValidBcd(const uint8_t v) { return (v & 0x0Fu) <= 9u && (v >> 4) <= 9u; }
uint8_t bcdToDec(const uint8_t v) { return static_cast<uint8_t>((v >> 4) * 10u + (v & 0x0Fu)); }
uint8_t decToBcd(const uint8_t v) { return static_cast<uint8_t>(((v / 10u) << 4) | (v % 10u)); }

bool readUtcTime(uint8_t& hour, uint8_t& minute) {
  uint8_t raw[7] = {};
  if (!x4ci2c::readRegs(x4c::kAddrPcf8563, kRegTime, raw, sizeof(raw))) {
    return false;
  }
  if (raw[0] & kVlFlag) {
    return false;  // oscillator stopped -> time not trustworthy
  }
  const uint8_t minBcd = raw[1] & 0x7Fu;
  const uint8_t hourBcd = raw[2] & 0x3Fu;
  if (!isValidBcd(minBcd) || !isValidBcd(hourBcd)) {
    return false;
  }
  minute = bcdToDec(minBcd);
  hour = bcdToDec(hourBcd);
  return hour <= 23 && minute <= 59;
}

}  // namespace

void HalClock::begin() {
  uint8_t status = 0;
  if (!x4ci2c::readReg8(x4c::kAddrPcf8563, kRegControlStatus1, status)) {
    _available = false;
    LOG_INF("CLK", "RTC not found");
    return;
  }
  (void)x4ci2c::writeReg(x4c::kAddrPcf8563, kRegClkout, kClkoutDisabled);
  _available = true;
  LOG_INF("CLK", "PCF8563 RTC found");
}

bool HalClock::getTime(uint8_t& hour, uint8_t& minute) const {
  if (!_available) {
    return false;
  }

  const unsigned long now = millis();
  if (_lastPollMs != 0 && (now - _lastPollMs) < CLOCK_POLL_MS) {
    hour = _cachedHour;
    minute = _cachedMinute;
    return _hasCachedTime;
  }

  uint8_t h = 0;
  uint8_t m = 0;
  if (!readUtcTime(h, m)) {
    if (!_hasCachedTime) {
      return false;
    }
    _lastPollMs = now;
    hour = _cachedHour;
    minute = _cachedMinute;
    return true;
  }
  _cachedHour = h;
  _cachedMinute = m;
  _lastPollMs = now;
  _hasCachedTime = true;
  hour = _cachedHour;
  minute = _cachedMinute;
  return true;
}

bool HalClock::getLocalTime(uint8_t& hour, uint8_t& minute, uint8_t utcOffsetQuarterHoursBiased) const {
  uint8_t h = 0;
  uint8_t m = 0;
  if (!getTime(h, m)) {
    return false;
  }

  if (utcOffsetQuarterHoursBiased > 104) {
    utcOffsetQuarterHoursBiased = 104;
  }
  const int offsetQuarterHours = static_cast<int>(utcOffsetQuarterHoursBiased) - 48;
  int totalMinutes = static_cast<int>(h) * 60 + static_cast<int>(m) + offsetQuarterHours * 15;
  totalMinutes = ((totalMinutes % 1440) + 1440) % 1440;
  hour = static_cast<uint8_t>(totalMinutes / 60);
  minute = static_cast<uint8_t>(totalMinutes % 60);
  return true;
}

bool HalClock::formatTime(char* buf, size_t bufSize, uint8_t utcOffsetQuarterHoursBiased, bool use12Hour) const {
  if (bufSize < (use12Hour ? 9u : 6u)) {
    return false;
  }
  uint8_t hour24 = 0;
  uint8_t min = 0;
  if (!getLocalTime(hour24, min, utcOffsetQuarterHoursBiased)) {
    return false;
  }

  if (use12Hour) {
    const bool pm = hour24 >= 12;
    int hour12 = hour24 % 12;
    if (hour12 == 0) {
      hour12 = 12;
    }
    snprintf(buf, bufSize, "%d:%02d %s", hour12, min, pm ? "PM" : "AM");
  } else {
    snprintf(buf, bufSize, "%02d:%02d", hour24, min);
  }
  return true;
}

bool HalClock::setUtc(const uint16_t year, const uint8_t month, const uint8_t day, const uint8_t hour,
                      const uint8_t minute, const uint8_t second) {
  if (!_available || hour > 23 || minute > 59 || second > 59 || month < 1 || month > 12 || day < 1 || day > 31) {
    return false;
  }
  uint16_t clampedYear = year;
  if (clampedYear < 2020) {
    clampedYear = 2020;
  } else if (clampedYear > 2099) {
    clampedYear = 2099;
  }
  const uint8_t payload[7] = {
      decToBcd(second),  // bit7=0 clears VL flag
      decToBcd(minute),
      decToBcd(hour),
      decToBcd(day),
      0,  // weekday unused
      decToBcd(month),
      decToBcd(static_cast<uint8_t>(clampedYear % 100)),
  };
  if (!x4ci2c::writeRegs(x4c::kAddrPcf8563, kRegTime, payload, sizeof(payload))) {
    return false;
  }
  _lastPollMs = 0;
  _cachedHour = hour;
  _cachedMinute = minute;
  _hasCachedTime = true;
  LOG_INF("CLK", "RTC set to %04u-%02u-%02u %02u:%02u:%02u UTC", clampedYear, month, day, hour, minute, second);
  return true;
}
