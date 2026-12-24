#include "Ssd1677Driver.h"

#include <HalTime.h>
#include <X4cPins.h>

#include <algorithm>

namespace freeink {
namespace {

constexpr uint8_t CMD_SOFT_RESET = 0x12;
constexpr uint8_t CMD_BOOSTER_SOFT_START = 0x0C;
constexpr uint8_t CMD_DRIVER_OUTPUT_CONTROL = 0x01;
constexpr uint8_t CMD_BORDER_WAVEFORM = 0x3C;
constexpr uint8_t CMD_TEMP_SENSOR_CONTROL = 0x18;
constexpr uint8_t CMD_DATA_ENTRY_MODE = 0x11;
constexpr uint8_t CMD_SET_RAM_X_RANGE = 0x44;
constexpr uint8_t CMD_SET_RAM_Y_RANGE = 0x45;
constexpr uint8_t CMD_SET_RAM_X_COUNTER = 0x4E;
constexpr uint8_t CMD_SET_RAM_Y_COUNTER = 0x4F;
constexpr uint8_t CMD_WRITE_RAM_BW = 0x24;
constexpr uint8_t CMD_WRITE_RAM_RED = 0x26;
constexpr uint8_t CMD_AUTO_WRITE_BW_RAM = 0x46;
constexpr uint8_t CMD_AUTO_WRITE_RED_RAM = 0x47;
constexpr uint8_t CMD_DISPLAY_UPDATE_CTRL1 = 0x21;
constexpr uint8_t CMD_DISPLAY_UPDATE_CTRL2 = 0x22;
constexpr uint8_t CMD_MASTER_ACTIVATION = 0x20;
constexpr uint8_t CTRL1_NORMAL = 0x00;
constexpr uint8_t CTRL1_BYPASS_RED = 0x40;
constexpr uint8_t CMD_WRITE_TEMP = 0x1A;
constexpr uint8_t CMD_DEEP_SLEEP = 0x10;

// Stock X4 / GDEQ0426T82 waveform constants.
constexpr uint8_t kBooster[5] = {0xAE, 0xC7, 0xC3, 0xC0, 0x80};
constexpr uint8_t kDriverOutputScan = 0x02;
constexpr uint8_t kBorderInit = 0x80;
constexpr uint8_t kBorderActive = 0xC0;
constexpr uint8_t kHalfRefreshTemp = 0x5A;
constexpr uint8_t kSeqFull = 0xF7;
constexpr uint8_t kSeqHalf = 0xD7;
constexpr uint8_t kSeqFast = 0xFC;

}  // namespace

Ssd1677Driver::Ssd1677Driver()
    : _w(x4c::kDisplayWidth),
      _h(x4c::kDisplayHeight),
      _wb(x4c::kDisplayWidthBytes),
      _bufferSize(x4c::kDisplayBufferSize) {}

uint32_t Ssd1677Driver::spiHz() const { return x4c::kEpdSpiHz; }

PanelGeometry Ssd1677Driver::geometry() const { return {_w, _h, _wb, _bufferSize}; }

void Ssd1677Driver::begin(EpdBus& bus) {
  bus.reset();
  initController(bus);
}

void Ssd1677Driver::initController(EpdBus& bus) {
  constexpr uint8_t TEMP_SENSOR_INTERNAL = 0x80;

  bus.cmd(CMD_SOFT_RESET);
  delay(10);
  bus.waitBusy(" CMD_SOFT_RESET");

  bus.cmd(CMD_TEMP_SENSOR_CONTROL);
  bus.data(TEMP_SENSOR_INTERNAL);

  bus.cmd(CMD_BOOSTER_SOFT_START);
  for (uint8_t b : kBooster) {
    bus.data(b);
  }

  bus.cmd(CMD_DRIVER_OUTPUT_CONTROL);
  bus.data((_h - 1) % 256);
  bus.data((_h - 1) / 256);
  bus.data(kDriverOutputScan);

  bus.cmd(CMD_BORDER_WAVEFORM);
  bus.data(kBorderInit);

  setRamArea(bus, 0, 0, _w, _h);

  bus.cmd(CMD_AUTO_WRITE_BW_RAM);
  bus.data(0xF7);
  bus.waitBusy(" CMD_AUTO_WRITE_BW_RAM");

  bus.cmd(CMD_AUTO_WRITE_RED_RAM);
  bus.data(0xF7);
  bus.waitBusy(" CMD_AUTO_WRITE_RED_RAM");

  _isScreenOn = false;
  _needsInitialFull = true;
}

void Ssd1677Driver::setRamArea(EpdBus& bus, uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
  const uint16_t xStart = x;
  const uint16_t xEnd = x + w - 1;
  y = _h - y - h;

  bus.cmd(CMD_DATA_ENTRY_MODE);
  bus.data(0x01);  // X increment, Y decrement

  bus.cmd(CMD_SET_RAM_X_RANGE);
  bus.data(xStart % 256);
  bus.data(xStart / 256);
  bus.data(xEnd % 256);
  bus.data(xEnd / 256);

  bus.cmd(CMD_SET_RAM_Y_RANGE);
  bus.data((y + h - 1) % 256);
  bus.data((y + h - 1) / 256);
  bus.data(y % 256);
  bus.data(y / 256);

  bus.cmd(CMD_SET_RAM_X_COUNTER);
  bus.data(xStart % 256);
  bus.data(xStart / 256);

  bus.cmd(CMD_SET_RAM_Y_COUNTER);
  bus.data((y + h - 1) % 256);
  bus.data((y + h - 1) / 256);
}

void Ssd1677Driver::writeRam(EpdBus& bus, uint8_t ramCmd, const uint8_t* data, uint32_t size) {
  bus.sendPlane(ramCmd, data, size);
}

void Ssd1677Driver::writeRamInverted(EpdBus& bus, uint8_t ramCmd, const uint8_t* data, uint32_t size) {
  alignas(4) uint8_t chunk[512];
  bus.beginTxn();
  bus.rawCmd(ramCmd);
  for (uint32_t offset = 0; offset < size; offset += sizeof(chunk)) {
    const uint32_t n = std::min<uint32_t>(sizeof(chunk), size - offset);
    for (uint32_t i = 0; i < n; ++i) chunk[i] = static_cast<uint8_t>(~data[offset + i]);
    bus.rawWriteBytes(chunk, n);
  }
  bus.endTxn();
}

void Ssd1677Driver::refresh(EpdBus& bus, RefreshMode mode, bool turnOff) {
  _pendingPowerOff = false;

  bus.cmd(CMD_DISPLAY_UPDATE_CTRL1);
  bus.data((mode == RefreshMode::Fast) ? CTRL1_NORMAL : CTRL1_BYPASS_RED);

  const uint8_t seq = (mode == RefreshMode::Fast)   ? kSeqFast
                      : (mode == RefreshMode::Half) ? kSeqHalf
                                                    : kSeqFull;

  bus.cmd(CMD_BORDER_WAVEFORM);
  bus.data(kBorderActive);

  if (mode == RefreshMode::Half) {
    bus.cmd(CMD_WRITE_TEMP);
    bus.data(kHalfRefreshTemp);
  }
  bus.cmd(CMD_DISPLAY_UPDATE_CTRL2);
  bus.data(seq);
  bus.cmd(CMD_MASTER_ACTIVATION);
  bus.waitRefreshComplete("refresh");

  const bool sequencePowersOff = (seq & 0x03) != 0;
  _isScreenOn = !sequencePowersOff;
  if (turnOff && !sequencePowersOff) {
    _pendingPowerOff = true;
  }
}

void Ssd1677Driver::powerOffController(EpdBus& bus) {
  if (!_isScreenOn) return;
  bus.cmd(CMD_BORDER_WAVEFORM);
  bus.data(kBorderInit);
  bus.cmd(CMD_DISPLAY_UPDATE_CTRL2);
  bus.data(0x03);  // ANALOG_OFF_PHASE | CLOCK_OFF
  bus.cmd(CMD_MASTER_ACTIVATION);
  delay(200);
  bus.waitBusy(" display power-down");
  _isScreenOn = false;
}

void Ssd1677Driver::display(EpdBus& bus, const uint8_t* fb, RefreshMode mode, bool turnOff) {
  if (!turnOff && _needsInitialFull) {
    _needsInitialFull = false;
    mode = RefreshMode::Half;
  }

  setRamArea(bus, 0, 0, _w, _h);
  writeRam(bus, CMD_WRITE_RAM_BW, fb, _bufferSize);
  if (mode != RefreshMode::Fast) {
    writeRam(bus, CMD_WRITE_RAM_RED, fb, _bufferSize);
  } else if (_darkBackground) {
    writeRamInverted(bus, CMD_WRITE_RAM_RED, fb, _bufferSize);
  }

  refresh(bus, mode, turnOff);

  setRamArea(bus, 0, 0, _w, _h);
  writeRam(bus, CMD_WRITE_RAM_BW, fb, _bufferSize);
  writeRam(bus, CMD_WRITE_RAM_RED, fb, _bufferSize);

  if (_pendingPowerOff) {
    _pendingPowerOff = false;
    powerOffController(bus);
  }
}

void Ssd1677Driver::deepSleep(EpdBus& bus) {
  powerOffController(bus);
  bus.cmd(CMD_DEEP_SLEEP);
  bus.data(0x03);
}

PanelDriver& ssd1677Driver() {
  static Ssd1677Driver instance;
  return instance;
}

}  // namespace freeink
