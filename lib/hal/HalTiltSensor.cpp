#include "HalTiltSensor.h"

#include <HalTime.h>
#include <Logging.h>

#include <algorithm>

#include "X4cI2c.h"
#include "X4cPins.h"

HalTiltSensor halTiltSensor;

namespace {

// QMI8658 register map.
constexpr uint8_t kRegWhoAmI = 0x00;
constexpr uint8_t kWhoAmIValue = 0x05;
constexpr uint8_t kRegCtrl1 = 0x02;
constexpr uint8_t kRegCtrl2 = 0x03;
constexpr uint8_t kRegCtrl3 = 0x04;
constexpr uint8_t kRegCtrl5 = 0x06;
constexpr uint8_t kRegCtrl7 = 0x08;
constexpr uint8_t kRegAxL = 0x35;  // 12 contiguous bytes: AX, AY, AZ, GX, GY, GZ

constexpr uint8_t kCtrl1AutoInc = 1u << 6;
constexpr uint8_t kCtrl1SensorDisable = 1u << 0;
constexpr uint8_t kCtrl2Fs4gOdr235Hz = (0b001u << 4) | 0x05;       // +/-4g (8192 LSB/g), ~235 Hz
constexpr uint8_t kCtrl3Fs512DpsOdr235Hz = (0b101u << 4) | 0x05;   // +/-512 dps (64 LSB/dps), ~235 Hz
// Gyro hardware LPF enabled at 13.37% of ODR (~31 Hz, ~6 ms lag); accel LPF off so shocks stay sharp.
constexpr uint8_t kCtrl5GyroLpf13Pct = (0b11u << 5) | (1u << 4);
constexpr uint8_t kCtrl7EnableAccGyro = 0x03;
constexpr uint8_t kCtrl7DisableAll = 0x00;

// Gyro thresholds in raw LSB (+/-512 dps => 64 LSB/dps).
constexpr int32_t kGyroLsbPerDps = 64;
constexpr int32_t kLsbMsPerDeg = kGyroLsbPerDps * 1000;
constexpr int32_t kStartRateLsb = 55 * kGyroLsbPerDps;
constexpr int32_t kPeakRateLsb = 90 * kGyroLsbPerDps;
constexpr int32_t kNeutralRateLsb = 25 * kGyroLsbPerDps;
constexpr int32_t kReturnRateLsb = 40 * kGyroLsbPerDps;
constexpr int32_t kStillRateLsb = 25 * kGyroLsbPerDps;
constexpr int32_t kBiasMaxQ4 = 35 * kGyroLsbPerDps * 16;

// Integrated rotation angle thresholds (LSB * ms).
constexpr int32_t kMinOutAngleLsbMs = 11 * kLsbMsPerDeg;     // 11 deg effortless outward twist
constexpr int32_t kMinReturnAngleLsbMs = 5 * kLsbMsPerDeg;   // 5 deg early trigger on snap-back
constexpr int32_t kMaxReturnAngleLsbMs = 10 * kLsbMsPerDeg;  // cap required return on big flicks

// Accelerometer magnitude squared bounds in scaled units (raw >> 5 => 1g = 256, 1g^2 = 65536).
// Allows brisk wrist flicks while rejecting freefall (< 0.40g) and hard impacts/knocks (> 2.00g).
constexpr int32_t kMinAccelMagSq = 102 * 102;  // 0.40g
constexpr int32_t kMaxAccelMagSq = 512 * 512;  // 2.00g

int16_t readI16Le(const uint8_t* p) {
  return static_cast<int16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

int32_t absI32(const int32_t v) { return v < 0 ? -v : v; }

bool qmiPresentAt(const uint8_t addr) {
  uint8_t who = 0;
  return x4ci2c::readReg8(addr, kRegWhoAmI, who) && who == kWhoAmIValue;
}

}  // namespace

void HalTiltSensor::resetGestureState() {
  _state = State::Idle;
  _outDir = 0;
  _outAngleLsbMs = 0;
  _outPeakRateLsb = 0;
  _outSumAbsGx = 0;
  _outSumAbsGy = 0;
  _outSumAbsGz = 0;
  _retAngleLsbMs = 0;
  _retPeakRateLsb = 0;
  _retSumAbsGx = 0;
  _retSumAbsGy = 0;
  _retSumAbsGz = 0;
  _shockUntilMs = 0;
  _lastSampleMs = 0;
}

bool HalTiltSensor::powerDown() const {
  // Disable both sensor engines and internal oscillator (do not short-circuit).
  const bool sensorsOff = x4ci2c::writeReg(_addr, kRegCtrl7, kCtrl7DisableAll);
  const bool oscOff = x4ci2c::writeReg(_addr, kRegCtrl1, kCtrl1AutoInc | kCtrl1SensorDisable);
  return sensorsOff && oscOff;
}

bool HalTiltSensor::readSample(ImuSample& out) const {
  uint8_t raw[12]{};
  if (!x4ci2c::readRegs(_addr, kRegAxL, raw, sizeof(raw))) {
    return false;
  }
  out.ax = readI16Le(raw + 0);
  out.ay = readI16Le(raw + 2);
  out.az = readI16Le(raw + 4);
  out.gx = readI16Le(raw + 6);
  out.gy = readI16Le(raw + 8);
  out.gz = readI16Le(raw + 10);
  return true;
}

void HalTiltSensor::recordFailure() {
  _lastRetryMs = millis();
  ++_consecutiveFailures;
  if (_consecutiveFailures >= MAX_CONSECUTIVE_FAILURES) {
    _available = false;
    LOG_ERR("GYR", "IMU disabled after %u failures", _consecutiveFailures);
  }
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
                          x4ci2c::writeReg(_addr, kRegCtrl2, kCtrl2Fs4gOdr235Hz) &&
                          x4ci2c::writeReg(_addr, kRegCtrl3, kCtrl3Fs512DpsOdr235Hz) &&
                          x4ci2c::writeReg(_addr, kRegCtrl5, kCtrl5GyroLpf13Pct) &&
                          x4ci2c::writeReg(_addr, kRegCtrl7, kCtrl7EnableAccGyro);
  if (!configured) {
    powerDown();
    _addr = 0;
    LOG_ERR("GYR", "IMU config failed");
    return;
  }

  _available = true;
  _consecutiveFailures = 0;
  _lastRetryMs = 0;
  _lastPollMs = millis();
  resetGestureState();
  if (!powerDown()) {
    _isAwake = true;
    _lastRetryMs = millis();
    LOG_ERR("GYR", "IMU standby failed");
  } else {
    _isAwake = false;
  }
  LOG_INF("GYR", "QMI8658 initialized (0x%02X)", _addr);
}

bool HalTiltSensor::wake() {
  if (!_available) {
    return false;
  }
  if (!x4ci2c::writeReg(_addr, kRegCtrl1, kCtrl1AutoInc) || !x4ci2c::writeReg(_addr, kRegCtrl7, kCtrl7EnableAccGyro)) {
    LOG_ERR("GYR", "IMU wake failed");
    recordFailure();
    return false;
  }
  const unsigned long now = millis();
  _consecutiveFailures = 0;
  _lastPollMs = now;
  _wakeMs = now;
  resetGestureState();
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
  resetGestureState();
  _isAwake = false;
  return true;
}

void HalTiltSensor::update(const bool enabled, const bool inReader) {
  if (!_available) {
    return;
  }

  const unsigned long now = millis();
  const bool wantAwake = enabled && inReader;
  if (wantAwake && !_isAwake) {
    if (_lastRetryMs == 0 || (now - _lastRetryMs) >= POWER_RETRY_MS) {
      _isAwake = wake();
    }
    return;
  }
  if (!wantAwake && _isAwake) {
    if (_lastRetryMs == 0 || (now - _lastRetryMs) >= POWER_RETRY_MS) {
      _isAwake = !deepSleep();
    }
    return;
  }
  if (!wantAwake) {
    return;
  }

  if ((now - _wakeMs) < WAKE_STABILIZE_MS || (now - _lastPollMs) < POLL_INTERVAL_MS) {
    return;
  }
  _lastPollMs = now;

  ImuSample s{};
  if (!readSample(s)) {
    return;
  }

  int32_t dtMs = static_cast<int32_t>(POLL_INTERVAL_MS);
  if (_lastSampleMs == 0 || now <= _lastSampleMs || (now - _lastSampleMs) > MAX_DT_MS) {
    if (_state == State::OutStroke || _state == State::WaitReturn) {
      _state = State::Idle;
    }
  } else {
    dtMs = static_cast<int32_t>(now - _lastSampleMs);
  }
  _lastSampleMs = now;

  // Check orientation-invariant linear acceleration magnitude for shocks/drops.
  const int32_t axS = static_cast<int32_t>(s.ax) >> 5;
  const int32_t ayS = static_cast<int32_t>(s.ay) >> 5;
  const int32_t azS = static_cast<int32_t>(s.az) >> 5;
  const int32_t accelMagSq = axS * axS + ayS * ayS + azS * azS;
  if (accelMagSq < kMinAccelMagSq || accelMagSq > kMaxAccelMagSq) {
    _shockUntilMs = now + SHOCK_LOCKOUT_MS;
    if (_state == State::OutStroke || _state == State::WaitReturn) {
      LOG_DBG("GYR", "Shock veto (a2=%ld)", static_cast<long>(accelMagSq));
      _state = State::Idle;
    }
    return;
  }
  if (_shockUntilMs != 0) {
    if (static_cast<long>(now - _shockUntilMs) < 0) {
      return;
    }
    _shockUntilMs = 0;
  }

  const int32_t gx = static_cast<int32_t>(s.gx) - (_biasGxQ4 >> 4);
  const int32_t gy = static_cast<int32_t>(s.gy) - (_biasGyQ4 >> 4);
  const int32_t gz = static_cast<int32_t>(s.gz) - (_biasGzQ4 >> 4);
  const int32_t absGx = absI32(gx);
  const int32_t absGy = absI32(gy);
  const int32_t absGz = absI32(gz);

  // Slowly adapt zero-rate bias while stationary.
  if (_state == State::Idle && absGx < kStillRateLsb && absGy < kStillRateLsb && absGz < kStillRateLsb) {
    _biasGxQ4 = std::clamp(_biasGxQ4 + (((static_cast<int32_t>(s.gx) << 4) - _biasGxQ4) >> 5), -kBiasMaxQ4, kBiasMaxQ4);
    _biasGyQ4 = std::clamp(_biasGyQ4 + (((static_cast<int32_t>(s.gy) << 4) - _biasGyQ4) >> 5), -kBiasMaxQ4, kBiasMaxQ4);
    _biasGzQ4 = std::clamp(_biasGzQ4 + (((static_cast<int32_t>(s.gz) << 4) - _biasGzQ4) >> 5), -kBiasMaxQ4, kBiasMaxQ4);
  }

  if (_state == State::Cooldown) {
    if ((now - _lastFlickMs) >= COOLDOWN_MS && absGx < kNeutralRateLsb) {
      _state = State::Idle;
    }
    return;
  }

  if (_state == State::Idle) {
    if (absGx >= kStartRateLsb) {
      _state = State::OutStroke;
      _outDir = gx > 0 ? 1 : -1;
      _strokeStartMs = now;
      _outAngleLsbMs = absGx * dtMs;
      _outPeakRateLsb = absGx;
      _outSumAbsGx = absGx * dtMs;
      _outSumAbsGy = absGy * dtMs;
      _outSumAbsGz = absGz * dtMs;
    }
    return;
  }

  if (_state == State::OutStroke) {
    if ((now - _strokeStartMs) > MAX_OUT_STROKE_MS) {
      LOG_DBG("GYR", "Out stroke timeout (%lddeg)", static_cast<long>(_outAngleLsbMs / kLsbMsPerDeg));
      _state = State::Idle;
      return;
    }
    const int32_t dirRate = gx * _outDir;
    if (dirRate >= kNeutralRateLsb) {
      _outAngleLsbMs += dirRate * dtMs;
      if (dirRate > _outPeakRateLsb) {
        _outPeakRateLsb = dirRate;
      }
      _outSumAbsGx += absGx * dtMs;
      _outSumAbsGy += absGy * dtMs;
      _outSumAbsGz += absGz * dtMs;
      return;
    }

    // Outward stroke finished (paused or already reversing). Validate before arming return.
    const int32_t maxOther = std::max(_outSumAbsGy, _outSumAbsGz);
    const bool angleOk = _outAngleLsbMs >= kMinOutAngleLsbMs;
    const bool peakOk = _outPeakRateLsb >= kPeakRateLsb;
    const bool axisOk = (_outSumAbsGx * 4) >= (maxOther * 5);
    if (!angleOk || !peakOk || !axisOk) {
      if (peakOk) {
        LOG_DBG("GYR", "Reject out (deg=%ld peak=%ld axis=%d)", static_cast<long>(_outAngleLsbMs / kLsbMsPerDeg),
                static_cast<long>(_outPeakRateLsb / kGyroLsbPerDps), axisOk ? 1 : 0);
      }
      _state = State::Idle;
      return;
    }

    _state = State::WaitReturn;
    _returnWaitStartMs = now;
    _retAngleLsbMs = 0;
    _retPeakRateLsb = 0;
    _retSumAbsGx = 0;
    _retSumAbsGy = 0;
    _retSumAbsGz = 0;
    // Fall through so an immediate reversal sample counts toward the return stroke.
  }

  if (_state == State::WaitReturn) {
    if ((now - _returnWaitStartMs) > RETURN_WINDOW_MS) {
      LOG_DBG("GYR", "Ignore one-way turn (%lddeg)", static_cast<long>(_outAngleLsbMs / kLsbMsPerDeg));
      _state = State::Idle;
      return;
    }
    const int32_t sameDirRate = gx * _outDir;
    if (sameDirRate >= kStartRateLsb) {
      LOG_DBG("GYR", "Ignore continued same-dir turn");
      _state = State::Idle;
      return;
    }
    const int32_t retRate = -sameDirRate;
    if (retRate >= kNeutralRateLsb) {
      _retAngleLsbMs += retRate * dtMs;
      if (retRate > _retPeakRateLsb) {
        _retPeakRateLsb = retRate;
      }
      _retSumAbsGx += absGx * dtMs;
      _retSumAbsGy += absGy * dtMs;
      _retSumAbsGz += absGz * dtMs;

      const int32_t reqReturn = std::clamp((_outAngleLsbMs * 35) / 100, kMinReturnAngleLsbMs, kMaxReturnAngleLsbMs);
      const bool retAxisOk = (_retSumAbsGx * 10) >= (std::max(_retSumAbsGy, _retSumAbsGz) * 9);
      if (_retAngleLsbMs >= reqReturn && _retPeakRateLsb >= kReturnRateLsb && retAxisOk) {
        _flickEvent = true;
        _hadActivity = true;
        _state = State::Cooldown;
        _lastFlickMs = now;
        LOG_INF("GYR", "Flick %s out=%lddeg peak=%lddps ret=%lddeg", _outDir > 0 ? "+" : "-",
                static_cast<long>(_outAngleLsbMs / kLsbMsPerDeg), static_cast<long>(_outPeakRateLsb / kGyroLsbPerDps),
                static_cast<long>(_retAngleLsbMs / kLsbMsPerDeg));
      }
    }
  }
}

bool HalTiltSensor::consumeFlick() {
  const bool val = _flickEvent;
  _flickEvent = false;
  return val;
}

bool HalTiltSensor::hadActivity() {
  const bool val = _hadActivity;
  _hadActivity = false;
  return val;
}

void HalTiltSensor::clearPendingEvents() {
  _flickEvent = false;
  _hadActivity = false;
}
