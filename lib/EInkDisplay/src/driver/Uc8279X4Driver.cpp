#include "Uc8279X4Driver.h"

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
constexpr uint8_t CMD_DEEP_SLEEP = 0x07;          // DSLP (check code 0xA5)
constexpr uint8_t CMD_DTM1 = 0x10;                // OLD plane
constexpr uint8_t CMD_DISPLAY_REFRESH = 0x12;     // DRF
constexpr uint8_t CMD_DTM2 = 0x13;                // NEW plane
constexpr uint8_t CMD_VCOM_DATA_INTERVAL = 0x50;  // CDI (1 byte)
constexpr uint8_t CMD_RESOLUTION = 0x61;          // TRES
constexpr uint8_t CMD_GATE_SOURCE_START = 0x65;   // GSST
constexpr uint8_t CMD_PARTIAL_WINDOW = 0x90;      // PTL
constexpr uint8_t CMD_PARTIAL_IN = 0x91;          // PTIN
constexpr uint8_t CMD_PARTIAL_OUT = 0x92;         // PTOUT
constexpr uint8_t CMD_CCSET = 0xE0;
constexpr uint8_t CMD_GATE_SCAN = 0xE1;
constexpr uint8_t CMD_TSSET = 0xE5;

constexpr uint8_t kPsr0 = 0x37;
constexpr uint8_t kPsr1 = 0x4D;
constexpr uint8_t kPfs = 0x20;
constexpr uint8_t kGateScan = 0x02;
constexpr uint8_t kCcset = 0x02;
constexpr uint8_t kTssetFull = 0x1E;
constexpr uint8_t kTssetFast = 0x5A;
constexpr uint8_t kCdiBwFull = 0x97;
constexpr uint8_t kCdiBwFast = 0xD7;
constexpr uint16_t kTresHeight = 600;
constexpr uint16_t kGateOffset = 120;

}  // namespace

Uc8279X4Driver::Uc8279X4Driver()
    : _w(x4c::kDisplayWidth),
      _h(x4c::kDisplayHeight),
      _wb(x4c::kDisplayWidthBytes),
      _tresH(kTresHeight),
      _bufferSize(x4c::kDisplayBufferSize) {}

uint32_t Uc8279X4Driver::spiHz() const { return x4c::kEpdSpiHz; }

PanelGeometry Uc8279X4Driver::geometry() const { return {_w, _h, _wb, _bufferSize}; }

void Uc8279X4Driver::initController(EpdBus& bus) {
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

  bus.cmd(CMD_GATE_SCAN);
  bus.data(kGateScan);

  _isScreenOn = false;
}

void Uc8279X4Driver::begin(EpdBus& bus) {
  bus.reset(50);
  initController(bus);
}

void Uc8279X4Driver::streamPlane(EpdBus& bus, uint8_t ramCmd, const uint8_t* fb, bool invert) {
  alignas(4) uint8_t chunk[512];
  auto sendWhite = [&](size_t bytes) {
    memset(chunk, 0xFF, sizeof(chunk));
    while (bytes > 0) {
      const size_t n = bytes > sizeof(chunk) ? sizeof(chunk) : bytes;
      bus.rawWriteBytes(chunk, n);
      bytes -= n;
    }
  };
  bus.beginTxn();
  bus.rawCmd(ramCmd);
  sendWhite(static_cast<size_t>(kGateOffset) * _wb);
  const size_t bodyBytes = static_cast<size_t>(_h) * _wb;
  if (!invert) {
    bus.rawWriteBytes(fb, bodyBytes);
  } else {
    size_t off = 0;
    while (off < bodyBytes) {
      const size_t rem = bodyBytes - off;
      const size_t n = rem > sizeof(chunk) ? sizeof(chunk) : rem;
      for (size_t i = 0; i < n; ++i) chunk[i] = static_cast<uint8_t>(~fb[off + i]);
      bus.rawWriteBytes(chunk, n);
      off += n;
    }
  }
  if (_tresH > kGateOffset + _h) {
    sendWhite(static_cast<size_t>(_tresH - kGateOffset - _h) * _wb);
  }
  bus.endTxn();
}

void Uc8279X4Driver::powerOnIfNeeded(EpdBus& bus, const char* tag) {
  if (_isScreenOn) return;
  bus.cmd(CMD_POWER_ON);
  bus.waitBusy(tag);
  _isScreenOn = true;
}

void Uc8279X4Driver::display(EpdBus& bus, const uint8_t* fb, RefreshMode mode, bool turnOff) {
  const bool fast = (mode != RefreshMode::Full) && !_needFullClear && _oldPlaneValid;

  streamPlane(bus, CMD_DTM2, fb);
  if (!fast) {
    bus.fillPlane(CMD_DTM1, 0xFF, static_cast<size_t>(_tresH) * _wb);
  } else if (_darkBackground) {
    streamPlane(bus, CMD_DTM1, fb, /*invert=*/true);
  }

  bus.cmd(CMD_VCOM_DATA_INTERVAL);
  bus.data(fast ? kCdiBwFast : kCdiBwFull);
  bus.cmd(CMD_CCSET);
  bus.data(kCcset);
  bus.cmd(CMD_TSSET);
  bus.data(fast ? kTssetFast : kTssetFull);
  if (fast) {
    bus.cmd(CMD_PFS);
    bus.data(kPfs);
    bus.cmd(CMD_GATE_SCAN);
    bus.data(kGateScan);
  }

  powerOnIfNeeded(bus, " 8279x4_PON");

  if (fast) {
    const uint16_t xEnd = _w - 1;
    const uint16_t yStart = kGateOffset;
    const uint16_t yEnd = kGateOffset + _h - 1;
    bus.cmd(CMD_PARTIAL_IN);
    bus.cmd(CMD_PARTIAL_WINDOW);
    bus.data(0x00);
    bus.data(0x00);
    bus.data(static_cast<uint8_t>(xEnd >> 8));
    bus.data(static_cast<uint8_t>(xEnd | 0x07));
    bus.data(static_cast<uint8_t>(yStart >> 8));
    bus.data(static_cast<uint8_t>(yStart & 0xFF));
    bus.data(static_cast<uint8_t>(yEnd >> 8));
    bus.data(static_cast<uint8_t>(yEnd & 0xFF));
    bus.data(0x01);
  }
  bus.cmd(CMD_PANEL_SETTING);
  bus.data(static_cast<uint8_t>(kPsr0 & 0xDF));  // REG=0 -> OTP
  bus.data(kPsr1);
  bus.cmd(CMD_DISPLAY_REFRESH);
  {
    const int8_t busyPin = bus.pins().busy;
    const unsigned long t0 = millis();
    while (gpio_get_level(static_cast<gpio_num_t>(busyPin)) == 1 && millis() - t0 < 50) delay(1);
  }
  bus.waitRefreshComplete(" 8279x4_DRF");

  if (fast) bus.cmd(CMD_PARTIAL_OUT);

  streamPlane(bus, CMD_DTM1, fb);
  _oldPlaneValid = true;
  _needFullClear = false;

  if (turnOff) {
    bus.cmd(CMD_POWER_OFF);
    bus.waitBusy(" 8279x4_POF");
    _isScreenOn = false;
  }
}

void Uc8279X4Driver::deepSleep(EpdBus& bus) {
  if (_isScreenOn) {
    bus.cmd(CMD_POWER_OFF);
    bus.waitBusy(" 8279x4 power-down");
    _isScreenOn = false;
  }
  bus.cmd(CMD_DEEP_SLEEP);
  bus.data(0xA5);
}

PanelDriver& uc8279X4Driver() {
  static Uc8279X4Driver instance;
  return instance;
}

}  // namespace freeink
