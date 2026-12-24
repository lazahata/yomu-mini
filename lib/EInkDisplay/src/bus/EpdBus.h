#pragma once

// Shared e-paper SPI/GPIO bus helper over native ESP-IDF spi_master + gpio.

#include <HalTime.h>
#include <driver/gpio.h>
#include <driver/spi_master.h>

#include <cstddef>
#include <cstdint>

namespace freeink {

enum class BusyPolarity : uint8_t {
  ActiveHigh,  // SSD1677: busy while HIGH
  UcIdleHigh,  // UC8179/UC8279 X4: delay one tick, then wait until BUSY_N is HIGH
};

struct EpdPins {
  int8_t sclk;
  int8_t mosi;
  int8_t cs;
  int8_t dc;
  int8_t rst;
  int8_t busy;
};

class EpdBus {
 public:
  using BusyWaitWork = void (*)(void* ctx);

  void begin(const EpdPins& pins, uint32_t spiHz, BusyPolarity busy);

  void reset(uint16_t extraSettleMs = 0);

  void cmd(uint8_t c);
  void data(uint8_t d);
  void data(const uint8_t* d, size_t len);

  void beginTxn();
  void endTxn();
  void rawCmd(uint8_t c);
  void rawWriteBytes(const uint8_t* d, size_t len);

  void waitBusy(const char* tag = nullptr, bool allowWork = false);
  void waitRefreshComplete(const char* tag = nullptr);

  void setBusyWaitSliceHook(bool (*sliceHook)(int8_t busyPin, uint8_t busyLevel)) { _busyWaitSliceHook = sliceHook; }
  void setBusyWaitWork(BusyWaitWork work, void* ctx) {
    _busyWaitWork = work;
    _busyWaitWorkCtx = ctx;
  }

  void sendPlane(uint8_t ramCmd, const uint8_t* plane, size_t len);
  void fillPlane(uint8_t ramCmd, uint8_t fillByte, size_t len);
  void sendPlaneFlipped(uint8_t ramCmd, const uint8_t* plane, uint16_t height, uint16_t widthBytes);
  void sendPlaneFlippedInverted(uint8_t ramCmd, const uint8_t* plane, uint16_t height, uint16_t widthBytes);

  const EpdPins& pins() const { return _pins; }

 private:
  static constexpr unsigned long BUSY_WAIT_HOOK_THRESHOLD_MS = 20;
  bool (*_busyWaitSliceHook)(int8_t busyPin, uint8_t busyLevel) = nullptr;
  BusyWaitWork _busyWaitWork = nullptr;
  void* _busyWaitWorkCtx = nullptr;

  bool runBusyWork(uint8_t busyLevel);
  void busyIdle(bool longWait, uint8_t busyLevel, uint8_t fallbackDelayMs) {
    if (longWait && _busyWaitSliceHook != nullptr && _busyWaitSliceHook(_pins.busy, busyLevel)) {
      return;
    }
    delay(fallbackDelayMs);
  }

  void spiWriteByte(uint8_t b);
  void spiWriteBytes(const uint8_t* d, size_t len);

  EpdPins _pins{-1, -1, -1, -1, -1, -1};
  spi_device_handle_t _dev = nullptr;
  bool _busInitialized = false;
  BusyPolarity _busy = BusyPolarity::ActiveHigh;
};

}  // namespace freeink
