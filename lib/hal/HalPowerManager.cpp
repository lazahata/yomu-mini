#include "HalPowerManager.h"

#include <HalTime.h>
#include <Logging.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <soc/rtc.h>

#include "HalGPIO.h"
#include "X4cI2c.h"
#include "X4cPins.h"

HalPowerManager powerManager;  // Singleton instance

namespace {

// CW2017 fuel gauge registers + OEM 80-byte BATINFO profile for the X4C/X4Pro cell.
constexpr uint8_t kCwRegVersion = 0x00;
constexpr uint8_t kCwRegSoc = 0x04;
constexpr uint8_t kCwRegMode = 0x08;
constexpr uint8_t kCwRegSocAlert = 0x0B;
constexpr uint8_t kCwRegBatinfo = 0x10;

constexpr uint8_t kCwModeNormal = 0x00;
constexpr uint8_t kCwModeRestart = 0x30;
constexpr uint8_t kCwModeDefault = 0xF0;
constexpr uint8_t kCwUpdateFlag = 0x80;
constexpr unsigned long kCwInitRetryMs = 1000;

constexpr uint8_t kCwBatinfo[80] = {
    0x50, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xaa, 0xbf, 0xb5, 0xb4, 0xa4, 0x9c, 0xeb, 0xe2,
    0xdf, 0xe5, 0xca, 0xa0, 0x8a, 0x62, 0x53, 0x48, 0x40, 0x3a, 0x32, 0xb1, 0xae, 0xda, 0xb5, 0xff,
    0xff, 0xff, 0xe8, 0xdb, 0xd9, 0xd6, 0xd4, 0xd2, 0xd0, 0xcb, 0xc3, 0xbc, 0x9e, 0x87, 0x7b, 0x71,
    0x72, 0x7c, 0x8c, 0xa3, 0xb7, 0xc8, 0xa5, 0x4f, 0x00, 0x00, 0xab, 0x02, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x23};

bool cwVersionIsRunning(const uint8_t version) { return (version & 0xFD) == 0x0D; }

bool cwReset() {
  if (!x4ci2c::writeReg(x4c::kAddrCw2017, kCwRegMode, kCwModeDefault)) return false;
  delay(20);
  if (!x4ci2c::writeReg(x4c::kAddrCw2017, kCwRegMode, kCwModeRestart)) return false;
  delay(20);
  if (!x4ci2c::writeReg(x4c::kAddrCw2017, kCwRegMode, kCwModeNormal)) return false;
  delay(20);
  return true;
}

bool cwWaitUntilReady() {
  bool versionReady = false;
  for (int i = 0; i < 50; ++i) {
    feedLoopWDT();
    uint8_t version = 0;
    if (x4ci2c::readReg8(x4c::kAddrCw2017, kCwRegVersion, version) && cwVersionIsRunning(version)) {
      versionReady = true;
      break;
    }
    delay(20);
  }
  if (!versionReady) return false;

  for (int i = 0; i < 30; ++i) {
    feedLoopWDT();
    uint8_t soc = 0;
    if (x4ci2c::readReg8(x4c::kAddrCw2017, kCwRegSoc, soc) && soc <= 100) return true;
    delay(100);
  }
  return false;
}

bool cwProfileMatches(bool& matches) {
  uint8_t config = 0;
  if (!x4ci2c::readReg8(x4c::kAddrCw2017, kCwRegSocAlert, config)) return false;
  if ((config & kCwUpdateFlag) == 0) {
    matches = false;
    return true;
  }
  for (uint8_t i = 0; i < sizeof(kCwBatinfo); ++i) {
    uint8_t stored = 0;
    if (!x4ci2c::readReg8(x4c::kAddrCw2017, static_cast<uint8_t>(kCwRegBatinfo + i), stored)) return false;
    if (stored != kCwBatinfo[i]) {
      matches = false;
      return true;
    }
  }
  matches = true;
  return true;
}

bool cwEnsureProfile() {
  uint8_t mode = 0;
  uint8_t version = 0;
  if (!x4ci2c::readReg8(x4c::kAddrCw2017, kCwRegMode, mode)) return false;
  if (!x4ci2c::readReg8(x4c::kAddrCw2017, kCwRegVersion, version)) return false;

  bool profileMatches = false;
  if (!cwProfileMatches(profileMatches)) return false;

  bool restartRequired = mode != kCwModeNormal || !cwVersionIsRunning(version);
  if (!profileMatches) {
    for (uint8_t i = 0; i < sizeof(kCwBatinfo); ++i) {
      if (!x4ci2c::writeReg(x4c::kAddrCw2017, static_cast<uint8_t>(kCwRegBatinfo + i), kCwBatinfo[i])) return false;
    }
    if (!x4ci2c::writeReg(x4c::kAddrCw2017, kCwRegSocAlert, kCwUpdateFlag)) return false;
    delay(20);
    restartRequired = true;
  }

  if (restartRequired) {
    if (!cwReset()) return false;
    return cwWaitUntilReady();
  }

  uint8_t soc = 0;
  if (!x4ci2c::readReg8(x4c::kAddrCw2017, kCwRegSoc, soc)) return false;
  if (soc <= 100) return true;

  if (!cwReset()) return false;
  return cwWaitUntilReady();
}

bool readCw2017Soc(uint16_t& out) {
  static bool initialized = false;
  static unsigned long lastInitAttemptMs = 0;

  const unsigned long now = millis();
  if (!initialized) {
    if (lastInitAttemptMs != 0 && (now - lastInitAttemptMs) < kCwInitRetryMs) {
      return false;
    }
    lastInitAttemptMs = now;
    initialized = cwEnsureProfile();
    if (!initialized) {
      return false;
    }
  }

  uint8_t mode = 0;
  uint8_t version = 0;
  uint8_t soc = 0;
  if (!x4ci2c::readReg8(x4c::kAddrCw2017, kCwRegMode, mode) || mode != kCwModeNormal ||
      !x4ci2c::readReg8(x4c::kAddrCw2017, kCwRegVersion, version) || !cwVersionIsRunning(version) ||
      !x4ci2c::readReg8(x4c::kAddrCw2017, kCwRegSoc, soc) || soc > 100) {
    initialized = false;
    return false;
  }

  out = soc;
  return true;
}

bool setCpuFrequencyMhz(const uint32_t mhz) {
  rtc_cpu_freq_config_t cur{};
  rtc_clk_cpu_freq_get_config(&cur);
  if (cur.freq_mhz == mhz) {
    return true;
  }
  rtc_cpu_freq_config_t next{};
  if (!rtc_clk_cpu_freq_mhz_to_config(mhz, &next)) {
    return false;
  }
  rtc_clk_cpu_freq_set_config_fast(&next);
  return true;
}

void holdPinLevel(const int8_t pin, const uint8_t level) {
  const auto g = static_cast<gpio_num_t>(pin);
  gpio_hold_dis(g);
  gpio_config_t cfg{};
  cfg.pin_bit_mask = 1ULL << pin;
  cfg.mode = GPIO_MODE_OUTPUT;
  gpio_config(&cfg);
  gpio_set_level(g, level);
  gpio_hold_en(g);
}

}  // namespace

void HalPowerManager::begin() { normalFreq = static_cast<int>(getCpuFrequencyMhz()); }

void HalPowerManager::setPowerSaving(bool enabled) {
  if (normalFreq <= 0) {
    return;
  }

  wifi_mode_t wifiMode = WIFI_MODE_NULL;
  if (esp_wifi_get_mode(&wifiMode) == ESP_OK && wifiMode != WIFI_MODE_NULL) {
    enabled = false;
  }

  if (lockCount == 0 && enabled && !isLowPower) {
    LOG_DBG("PWR", "Going to low-power mode");
    if (!setCpuFrequencyMhz(static_cast<uint32_t>(LOW_POWER_FREQ))) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", LOW_POWER_FREQ);
      return;
    }
    isLowPower = true;
  } else if ((!enabled || lockCount > 0) && isLowPower) {
    LOG_DBG("PWR", "Restoring normal CPU frequency");
    if (!setCpuFrequencyMhz(static_cast<uint32_t>(normalFreq))) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", normalFreq);
      return;
    }
    isLowPower = false;
  }
}

void HalPowerManager::startDeepSleep(HalGPIO& /*gpio*/) const {
  // Keep panel RESET HIGH so UC8179/UC8279 stays in deep sleep while its rail
  // settles, and hold the active-LOW SD enable (GPIO6) HIGH (powered off).
  holdPinLevel(x4c::kEpdRst, 1);
  holdPinLevel(x4c::kSdPowerPin, 1);

  // Wait for power button release so holding it does not immediately re-wake.
  gpio_config_t pwrCfg{};
  pwrCfg.pin_bit_mask = 1ULL << x4c::kBtnPower;
  pwrCfg.mode = GPIO_MODE_INPUT;
  pwrCfg.pull_up_en = GPIO_PULLUP_ENABLE;
  gpio_config(&pwrCfg);
  while (gpio_get_level(static_cast<gpio_num_t>(x4c::kBtnPower)) == 0) {
    feedLoopWDT();
    delay(50);
  }

  const auto pwrPin = static_cast<gpio_num_t>(x4c::kBtnPower);
  rtc_gpio_pullup_en(pwrPin);
  rtc_gpio_pulldown_dis(pwrPin);
  esp_sleep_enable_ext1_wakeup(1ULL << x4c::kBtnPower, ESP_EXT1_WAKEUP_ANY_LOW);
  esp_sleep_config_gpio_isolate();
  gpio_deep_sleep_hold_en();
  esp_deep_sleep_start();
  esp_restart();
}

uint16_t HalPowerManager::getBatteryPercentage() const {
  const unsigned long now = millis();
  if (_batteryHasSample && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
    return _batteryCachedPercent;
  }

  _batteryLastPollMs = now;
  uint16_t percent = 0;
  if (!readCw2017Soc(percent)) {
    return _batteryCachedPercent;
  }
  _batteryCachedPercent = percent;
  _batteryHasSample = true;
  return _batteryCachedPercent;
}

HalPowerManager::Lock::Lock() {
  ++powerManager.lockCount;
  powerManager.setPowerSaving(false);
}

HalPowerManager::Lock::~Lock() {
  if (powerManager.lockCount > 0) {
    --powerManager.lockCount;
  }
}
