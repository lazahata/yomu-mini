#include "HalTiltSensor.h"

#include <HalTime.h>
#include <Logging.h>

#include <cmath>

#include "X4cI2c.h"
#include "X4cPins.h"

HalTiltSensor halTiltSensor;  // Singleton instance

namespace {

// QMI8658 register map.
constexpr uint8_t kRegWhoAmI = 0x00;
constexpr uint8_t kWhoAmIValue = 0x05;
constexpr uint8_t kRegCtrl1 = 0x02;
constexpr uint8_t kRegCtrl3 = 0x04;
constexpr uint8_t kRegCtrl7 = 0x08;
constexpr uint8_t kRegGxL = 0x3B;

constexpr uint8_t kCtrl1AutoInc = 1u << 6;
constexpr uint8_t kCtrl1SensorDisable = 1u << 0;
constexpr uint8_t kCtrl3Fs512DpsOdr117Hz = (0b101u << 4) | 0x06;
// QMI8658 CTRL7: bit0 = aEN (accel), bit1 = gEN (gyro). Only gyro is used.
constexpr uint8_t kCtrl7EnableGyro = 0x02;
constexpr uint8_t kCtrl7DisableAll = 0x00;

constexpr float kGyroDpsPerLsb = 1.0f / 64.0f;  // +/-512 dps

bool qmiPresentAt(const uint8_t addr) {
  uint8_t who = 0;
  return x4ci2c::readReg8(addr, kRegWhoAmI, who) && who == kWhoAmIValue;
}

}  // namespace

bool HalTiltSensor::powerDown() const {
  const bool sensorsOff = x4ci2c::writeReg(_addr, kRegCtrl7, kCtrl7DisableAll);
  const bool oscOff = x4ci2c::writeReg(_addr, kRegCtrl1, kCtrl1AutoInc | kCtrl1SensorDisable);
  return sensorsOff && oscOff;
}

bool HalTiltSensor::readGyro(float& gx, float& gy, float& gz) const {
  uint8_t raw[6] = {};
  if (!x4ci2c::readRegs(_addr, kRegGxL, raw, sizeof(raw))) {
    return false;
  }
  const auto i16 = [&](const size_t o) -> int16_t {
    return static_cast<int16_t>(static_cast<uint16_t>(raw[o]) | (static_cast<uint16_t>(raw[o + 1]) << 8));
  };
  gx = i16(0) * kGyroDpsPerLsb;
  gy = i16(2) * kGyroDpsPerLsb;
  gz = i16(4) * kGyroDpsPerLsb;
  return true;
}

void HalTiltSensor::begin() {
  if (qmiPresentAt(x4c::kAddrQmi8658)) {
    _addr = x4c::kAddrQmi8658;
  } else if (qmiPresentAt(x4c::kAddrQmi8658Alt)) {
    _addr = x4c::kAddrQmi8658Alt;
  } else {
    LOG_DBG("GYR", "IMU not present");
    return;
  }

  const bool configured = x4ci2c::writeReg(_addr, kRegCtrl7, kCtrl7DisableAll) &&
                          x4ci2c::writeReg(_addr, kRegCtrl1, kCtrl1AutoInc) &&
                          x4ci2c::writeReg(_addr, kRegCtrl3, kCtrl3Fs512DpsOdr117Hz);
  if (!configured) {
    powerDown();
    _addr = 0;
    LOG_ERR("GYR", "IMU config failed");
    return;
  }

  _available = true;
  _consecutiveFailures = 0;
  _lastFailMs = 0;
  _initMs = millis();
  _lastPollMs = _initMs;
  if (!powerDown()) {
    _isAwake = true;
    LOG_ERR("GYR", "IMU standby failed");
  } else {
    _isAwake = false;
  }
  LOG_INF("GYR", "QMI8658 initialized (0x%02X)", _addr);
}

void HalTiltSensor::recordFailure() {
  _lastFailMs = millis();
  ++_consecutiveFailures;
  if (_consecutiveFailures >= MAX_CONSECUTIVE_FAILURES) {
    _available = false;
    LOG_ERR("GYR", "IMU disabled after %u failures", _consecutiveFailures);
  }
}

bool HalTiltSensor::wake() {
  if (!_available) {
    return false;
  }

  if (!x4ci2c::writeReg(_addr, kRegCtrl1, kCtrl1AutoInc) || !x4ci2c::writeReg(_addr, kRegCtrl7, kCtrl7EnableGyro)) {
    LOG_ERR("GYR", "IMU wake failed");
    recordFailure();
    return false;
  }

  const unsigned long now = millis();
  _consecutiveFailures = 0;
  _lastPollMs = now;
  _lastTiltMs = now;
  _wakeMs = now;
  _isAwake = true;
  return true;
}

bool HalTiltSensor::deepSleep() {
  if (!_available) {
    return false;
  }

  if (!powerDown()) {
    LOG_ERR("GYR", "IMU sleep failed");
    recordFailure();
    return false;
  }

  _consecutiveFailures = 0;
  clearPendingEvents();
  _inTilt = false;
  _isAwake = false;
  return true;
}

void HalTiltSensor::update(const uint8_t mode, const uint8_t orientation, const bool inReader) {
  if (!_available) {
    return;
  }

  const unsigned long now = millis();
  const bool wantAwake = (mode != TiltPageTurn::TILT_OFF) && inReader;
  if (wantAwake != _isAwake) {
    if (_consecutiveFailures > 0 && (now - _lastFailMs) < RETRY_BACKOFF_MS) {
      return;
    }
    if (wantAwake) {
      (void)wake();
    } else {
      (void)deepSleep();
    }
    return;
  }
  if (!wantAwake) {
    return;
  }

  if ((now - _wakeMs) < WAKE_STABILIZE_MS) {
    return;
  }

  if ((now - _lastPollMs) < POLL_INTERVAL_MS) {
    return;
  }
  _lastPollMs = now;

  float gx, gy, gz;
  if (!readGyro(gx, gy, gz)) {
    return;
  }

  float tiltAxis;
  switch (orientation) {
    case PanelOrientation::PORTRAIT:
      tiltAxis = mode == TiltPageTurn::TILT_INVERTED ? -gx : gx;
      break;
    case PanelOrientation::INVERTED:
      tiltAxis = mode == TiltPageTurn::TILT_INVERTED ? gx : -gx;
      break;
    case PanelOrientation::LANDSCAPE_CW:
      tiltAxis = mode == TiltPageTurn::TILT_INVERTED ? gy : -gy;
      break;
    case PanelOrientation::LANDSCAPE_CCW:
      tiltAxis = mode == TiltPageTurn::TILT_INVERTED ? -gy : gy;
      break;
    default:
      tiltAxis = gx;
      break;
  }

  if (_inTilt) {
    if (fabsf(tiltAxis) < NEUTRAL_RATE_DPS) {
      _inTilt = false;
    }
  } else {
    if ((now - _lastTiltMs) >= COOLDOWN_MS) {
      if (tiltAxis > RATE_THRESHOLD_DPS) {
        _tiltForwardEvent = true;
        _hadActivity = true;
        _inTilt = true;
        _lastTiltMs = now;
        LOG_INF("GYR", "Forward Trigger=(%.1f) dps", tiltAxis);
      } else if (tiltAxis < -RATE_THRESHOLD_DPS) {
        _tiltBackEvent = true;
        _hadActivity = true;
        _inTilt = true;
        _lastTiltMs = now;
        LOG_INF("GYR", "Backward Trigger=(%.1f) dps", tiltAxis);
      }
    }
  }
}

bool HalTiltSensor::wasTiltedForward() {
  const bool val = _tiltForwardEvent;
  _tiltForwardEvent = false;
  return val;
}

bool HalTiltSensor::wasTiltedBack() {
  const bool val = _tiltBackEvent;
  _tiltBackEvent = false;
  return val;
}

bool HalTiltSensor::hadActivity() {
  const bool val = _hadActivity;
  _hadActivity = false;
  return val;
}

void HalTiltSensor::clearPendingEvents() {
  _tiltForwardEvent = false;
  _tiltBackEvent = false;
  _hadActivity = false;
}
