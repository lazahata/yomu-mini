#include "Uc8179Driver.h"

#include <HalTime.h>
#include <X4cPins.h>
#include <driver/gpio.h>

#include <cstring>

namespace freeink {
namespace {

constexpr uint8_t CMD_PANEL_SETTING = 0x00;       // PSR
constexpr uint8_t CMD_POWER_OFF = 0x02;           // POF
constexpr uint8_t CMD_PFS = 0x03;                 // PFS
constexpr uint8_t CMD_POWER_ON = 0x04;            // PON
constexpr uint8_t CMD_BOOSTER_SOFT_START = 0x06;  // BTST
constexpr uint8_t CMD_DEEP_SLEEP = 0x07;          // DSLP (check code 0xA5)
constexpr uint8_t CMD_DTM1 = 0x10;                // OLD plane
constexpr uint8_t CMD_DISPLAY_REFRESH = 0x12;     // DRF
constexpr uint8_t CMD_DTM2 = 0x13;                // NEW plane
constexpr uint8_t CMD_VCOM_DATA_INTERVAL = 0x50;  // CDI
constexpr uint8_t CMD_RESOLUTION = 0x61;          // TRES
constexpr uint8_t CMD_GATE_SOURCE_START = 0x65;   // GSST
constexpr uint8_t CMD_PARTIAL_IN = 0x91;          // PTIN
constexpr uint8_t CMD_PARTIAL_OUT = 0x92;         // PTOUT
constexpr uint8_t CMD_CCSET = 0xE0;
constexpr uint8_t CMD_GATE_SCAN = 0xE1;
constexpr uint8_t CMD_POWER_SAVE = 0xE3;
constexpr uint8_t CMD_TSSET = 0xE5;

constexpr uint8_t kPsr0 = 0x3F;
constexpr uint8_t kPsr1 = 0x0A;
constexpr uint8_t kPfs = 0x20;
constexpr uint8_t kBtst[4] = {0x25, 0x25, 0x3C, 0x25};
constexpr uint8_t kGateScan = 0x02;
constexpr uint8_t kCcset = 0x02;
constexpr uint8_t kTssetFull = 0x1E;
constexpr uint8_t kTssetFast = 0x5A;
constexpr uint8_t kCdiActive = 0x29;
constexpr uint8_t kCdiIdle = 0xA9;
constexpr uint8_t kCdiInterval = 0x07;
constexpr uint16_t kTresHeight = 600;
constexpr uint8_t kPowerSave = 0x22;

}  // namespace

Uc8179Driver::Uc8179Driver()
    : _w(x4c::kDisplayWidth),
      _h(x4c::kDisplayHeight),
      _wb(x4c::kDisplayWidthBytes),
      _tresH(kTresHeight),
      _bufferSize(x4c::kDisplayBufferSize) {}

uint32_t Uc8179Driver::spiHz() const { return x4c::kEpdSpiHz; }

PanelGeometry Uc8179Driver::geometry() const { return {_w, _h, _wb, _bufferSize}; }

void Uc8179Driver::initController(EpdBus& bus) {
  bus.cmd(CMD_PANEL_SETTING);
  bus.data(kPsr0);
  bus.data(kPsr1);

  bus.cmd(CMD_RESOLUTION);
  bus.data(static_cast<uint8_t>((_w >> 8) & 0xFF));
  bus.data(static_cast<uint8_t>(_w & 0xFF));
  bus.data(static_cast<uint8_t>((_tresH >> 8) & 0xFF));
  bus.data(static_cast<uint8_t>(_tresH & 0xFF));

  bus.cmd(CMD_GATE_SOURCE_START);
  bus.data(0x00);
  bus.data(0x00);
  bus.data(0x00);
  bus.data(0x00);

  bus.cmd(CMD_PFS);
  bus.data(kPfs);

  bus.cmd(CMD_BOOSTER_SOFT_START);
  bus.data(kBtst[0]);
  bus.data(kBtst[1]);
  bus.data(kBtst[2]);
  bus.data(kBtst[3]);

  bus.cmd(CMD_GATE_SCAN);
  bus.data(kGateScan);

  bus.cmd(CMD_POWER_SAVE);
  bus.data(kPowerSave);

  _isScreenOn = false;
}

void Uc8179Driver::begin(EpdBus& bus) {
  bus.reset(50);
  initController(bus);
}

void Uc8179Driver::streamPlane(EpdBus& bus, uint8_t ramCmd, const uint8_t* fb, bool invert) {
  alignas(4) uint8_t chunk[512];
  bus.beginTxn();
  bus.rawCmd(ramCmd);
  for (int y = static_cast<int>(_h) - 1; y >= 0; --y) {
    const uint8_t* row = fb + static_cast<uint32_t>(y) * _wb;
    if (!invert) {
      bus.rawWriteBytes(row, _wb);
    } else {
      size_t off = 0;
      while (off < _wb) {
        const size_t rem = _wb - off;
        const size_t n = rem > sizeof(chunk) ? sizeof(chunk) : rem;
        for (size_t i = 0; i < n; ++i) chunk[i] = static_cast<uint8_t>(~row[off + i]);
        bus.rawWriteBytes(chunk, n);
        off += n;
      }
    }
  }
  if (_tresH > _h) {
    memset(chunk, 0xFF, sizeof(chunk));
    size_t padBytes = static_cast<size_t>(_tresH - _h) * _wb;
    while (padBytes > 0) {
      const size_t n = padBytes > sizeof(chunk) ? sizeof(chunk) : padBytes;
      bus.rawWriteBytes(chunk, n);
      padBytes -= n;
    }
  }
  bus.endTxn();
}

void Uc8179Driver::display(EpdBus& bus, const uint8_t* fb, RefreshMode mode, bool turnOff) {
  const bool scrub = (mode == RefreshMode::Half);
  const bool fast = (mode == RefreshMode::Fast) && !scrub && !_needFullClear && _oldPlaneValid;

  streamPlane(bus, CMD_DTM2, fb);
  if (!fast) {
    if (scrub) {
      streamPlane(bus, CMD_DTM1, fb, /*invert=*/true);
    } else {
      bus.fillPlane(CMD_DTM1, 0xFF, static_cast<size_t>(_tresH) * _wb);
    }
  } else if (_darkBackground) {
    streamPlane(bus, CMD_DTM1, fb, /*invert=*/true);
  }

  bus.cmd(CMD_VCOM_DATA_INTERVAL);
  bus.data(kCdiActive);
  bus.data(kCdiInterval);
  bus.cmd(CMD_CCSET);
  bus.data(kCcset);
  bus.cmd(CMD_TSSET);
  bus.data(fast ? kTssetFast : kTssetFull);
  bus.cmd(CMD_PANEL_SETTING);
  bus.data(static_cast<uint8_t>(kPsr0 & 0xDF));  // REG=0 -> OTP + SHL
  bus.data(kPsr1);
  if (fast) {
    bus.cmd(CMD_PFS);
    bus.data(kPfs);
    bus.cmd(CMD_GATE_SCAN);
    bus.data(kGateScan);
  }

  if (!_isScreenOn) {
    bus.cmd(CMD_POWER_ON);
    bus.waitBusy(" 8179_PON");
    _isScreenOn = true;
  }

  if (fast) bus.cmd(CMD_PARTIAL_IN);
  bus.cmd(CMD_DISPLAY_REFRESH);
  {
    const int8_t busyPin = bus.pins().busy;
    const unsigned long t0 = millis();
    while (gpio_get_level(static_cast<gpio_num_t>(busyPin)) == 1 && millis() - t0 < 50) delay(1);
  }
  bus.waitRefreshComplete(" 8179_DRF");

  if (fast) bus.cmd(CMD_PARTIAL_OUT);
  bus.cmd(CMD_VCOM_DATA_INTERVAL);
  bus.data(kCdiIdle);
  bus.data(kCdiInterval);

  streamPlane(bus, CMD_DTM1, fb);
  _oldPlaneValid = true;
  _needFullClear = false;

  if (turnOff) {
    bus.cmd(CMD_POWER_OFF);
    bus.waitBusy(" 8179_POF");
    _isScreenOn = false;
  }
}

void Uc8179Driver::deepSleep(EpdBus& bus) {
  if (_isScreenOn) {
    bus.cmd(CMD_POWER_OFF);
    bus.waitBusy(" 8179 power-down");
    _isScreenOn = false;
  }
  bus.cmd(CMD_DEEP_SLEEP);
  bus.data(0xA5);
}

PanelDriver& uc8179Driver() {
  static Uc8179Driver instance;
  return instance;
}

}  // namespace freeink
