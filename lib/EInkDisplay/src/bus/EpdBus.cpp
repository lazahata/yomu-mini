#include "EpdBus.h"

#include <Logging.h>
#include <driver/gpio.h>
#include <esp_memory_utils.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <cstring>

namespace freeink {

namespace {

constexpr size_t kMaxDmaBytes = 16384;
constexpr size_t kStageBytes = 256;

static DRAM_ATTR SemaphoreHandle_t s_epdRefreshDone = nullptr;

static void IRAM_ATTR epdBusyIsr(void* /*arg*/) {
  if (!s_epdRefreshDone) return;
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(s_epdRefreshDone, &woken);
  if (woken) portYIELD_FROM_ISR();
}

void pinOutput(const int8_t pin, const int level) {
  if (pin < 0) return;
  const auto g = static_cast<gpio_num_t>(pin);
  gpio_config_t cfg{};
  cfg.pin_bit_mask = 1ULL << pin;
  cfg.mode = GPIO_MODE_OUTPUT;
  gpio_config(&cfg);
  gpio_set_level(g, level);
}

void pinInput(const int8_t pin) {
  if (pin < 0) return;
  gpio_config_t cfg{};
  cfg.pin_bit_mask = 1ULL << pin;
  cfg.mode = GPIO_MODE_INPUT;
  cfg.pull_up_en = GPIO_PULLUP_DISABLE;
  cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
  gpio_config(&cfg);
}

inline void setPin(const int8_t pin, const int level) { gpio_set_level(static_cast<gpio_num_t>(pin), level); }

inline int readPin(const int8_t pin) { return gpio_get_level(static_cast<gpio_num_t>(pin)); }

}  // namespace

void EpdBus::begin(const EpdPins& pins, uint32_t spiHz, BusyPolarity busy) {
  _pins = pins;
  _busy = busy;

  if (!s_epdRefreshDone) {
    s_epdRefreshDone = xSemaphoreCreateBinary();
  }

  pinOutput(pins.cs, 1);
  pinOutput(pins.dc, 1);
  if (pins.rst >= 0) {
    gpio_hold_dis(static_cast<gpio_num_t>(pins.rst));
    pinOutput(pins.rst, 1);
  }
  pinInput(pins.busy);

  if (_dev) {
    spi_bus_remove_device(_dev);
    _dev = nullptr;
  }
  if (!_busInitialized) {
    spi_bus_config_t busCfg{};
    busCfg.mosi_io_num = pins.mosi;
    busCfg.miso_io_num = -1;
    busCfg.sclk_io_num = pins.sclk;
    busCfg.quadwp_io_num = -1;
    busCfg.quadhd_io_num = -1;
    busCfg.max_transfer_sz = static_cast<int>(kMaxDmaBytes);
    const esp_err_t err = spi_bus_initialize(SPI2_HOST, &busCfg, SPI_DMA_CH_AUTO);
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
      _busInitialized = true;
    } else {
      LOG_ERR("EPD", "spi_bus_initialize failed (%d)", static_cast<int>(err));
    }
  }
  if (_busInitialized) {
    spi_device_interface_config_t devCfg{};
    devCfg.mode = 0;
    devCfg.clock_speed_hz = static_cast<int>(spiHz);
    devCfg.spics_io_num = -1;
    devCfg.queue_size = 1;
    const esp_err_t err = spi_bus_add_device(SPI2_HOST, &devCfg, &_dev);
    if (err != ESP_OK) {
      LOG_ERR("EPD", "spi_bus_add_device failed (%d)", static_cast<int>(err));
    }
  }
}

void EpdBus::spiWriteByte(const uint8_t b) {
  if (!_dev) return;
  spi_transaction_t t{};
  t.flags = SPI_TRANS_USE_TXDATA;
  t.length = 8;
  t.tx_data[0] = b;
  spi_device_polling_transmit(_dev, &t);
}

void EpdBus::spiWriteBytes(const uint8_t* d, const size_t len) {
  if (!_dev || !d || len == 0) return;
  if (len <= 4) {
    spi_transaction_t t{};
    t.flags = SPI_TRANS_USE_TXDATA;
    t.length = len * 8;
    memcpy(t.tx_data, d, len);
    spi_device_polling_transmit(_dev, &t);
    return;
  }
  if (esp_ptr_dma_capable(d)) {
    size_t off = 0;
    while (off < len) {
      const size_t rem = len - off;
      const size_t n = rem > kMaxDmaBytes ? kMaxDmaBytes : rem;
      spi_transaction_t t{};
      t.length = n * 8;
      t.tx_buffer = d + off;
      spi_device_polling_transmit(_dev, &t);
      off += n;
    }
    return;
  }
  // Flash/PSRAM fallback: stage into DMA-capable stack buffer.
  alignas(4) uint8_t stage[kStageBytes];
  size_t off = 0;
  while (off < len) {
    const size_t rem = len - off;
    const size_t n = rem > sizeof(stage) ? sizeof(stage) : rem;
    memcpy(stage, d + off, n);
    spi_transaction_t t{};
    t.length = n * 8;
    t.tx_buffer = stage;
    spi_device_polling_transmit(_dev, &t);
    off += n;
  }
}

void EpdBus::reset(uint16_t extraSettleMs) {
  if (_pins.rst < 0) return;
  setPin(_pins.rst, 1);
  delay(10);
  setPin(_pins.rst, 0);
  delay(10);
  setPin(_pins.rst, 1);
  delay(10);
  if (extraSettleMs) {
    delay(extraSettleMs);
  }
}

void EpdBus::cmd(uint8_t c) {
  if (!_dev) return;
  spi_device_acquire_bus(_dev, portMAX_DELAY);
  setPin(_pins.dc, 0);
  setPin(_pins.cs, 0);
  spiWriteByte(c);
  setPin(_pins.cs, 1);
  spi_device_release_bus(_dev);
}

void EpdBus::data(uint8_t d) {
  if (!_dev) return;
  spi_device_acquire_bus(_dev, portMAX_DELAY);
  setPin(_pins.dc, 1);
  setPin(_pins.cs, 0);
  spiWriteByte(d);
  setPin(_pins.cs, 1);
  spi_device_release_bus(_dev);
}

void EpdBus::data(const uint8_t* d, size_t len) {
  if (!_dev) return;
  spi_device_acquire_bus(_dev, portMAX_DELAY);
  setPin(_pins.dc, 1);
  setPin(_pins.cs, 0);
  spiWriteBytes(d, len);
  setPin(_pins.cs, 1);
  spi_device_release_bus(_dev);
}

void EpdBus::beginTxn() {
  if (_dev) {
    spi_device_acquire_bus(_dev, portMAX_DELAY);
  }
  setPin(_pins.cs, 0);
}

void EpdBus::endTxn() {
  setPin(_pins.cs, 1);
  if (_dev) {
    spi_device_release_bus(_dev);
  }
}

void EpdBus::rawCmd(const uint8_t c) {
  setPin(_pins.dc, 0);
  spiWriteByte(c);
}

void EpdBus::rawWriteBytes(const uint8_t* d, size_t len) {
  setPin(_pins.dc, 1);
  spiWriteBytes(d, len);
}

bool EpdBus::runBusyWork(const uint8_t busyLevel) {
  if (!_busyWaitWork) {
    return false;
  }
  if (_busyWaitSliceHook != nullptr) {
    _busyWaitSliceHook(_pins.busy, busyLevel);
  }
  BusyWaitWork work = _busyWaitWork;
  void* ctx = _busyWaitWorkCtx;
  _busyWaitWork = nullptr;
  _busyWaitWorkCtx = nullptr;
  work(ctx);
  if (_busyWaitSliceHook != nullptr) {
    _busyWaitSliceHook(_pins.busy, busyLevel);
  }
  feedLoopWDT();
  return true;
}

void EpdBus::waitBusy(const char* tag, const bool allowWork) {
  const unsigned long start = millis();
  bool longWait = false;

  if (_busy == BusyPolarity::ActiveHigh) {
    while (readPin(_pins.busy) == 1) {
      feedLoopWDT();
      if (!longWait && millis() - start > BUSY_WAIT_HOOK_THRESHOLD_MS) {
        longWait = true;
      }
      if (allowWork && longWait && runBusyWork(1)) {
        continue;
      }
      busyIdle(longWait, 1, 1);
      if (millis() - start > 30000) break;
    }
  } else {
    delay(1);
    while (readPin(_pins.busy) == 0) {
      feedLoopWDT();
      if (!longWait && millis() - start > BUSY_WAIT_HOOK_THRESHOLD_MS) {
        longWait = true;
      }
      if (allowWork && longWait && runBusyWork(0)) {
        continue;
      }
      busyIdle(longWait, 0, 1);
      if (millis() - start > 30000) break;
    }
  }

  if (tag) {
    LOG_DBG("EPD", "Wait complete: %s (%lu ms)", tag, millis() - start);
  }
}

void EpdBus::waitRefreshComplete(const char* tag) {
  if (_busy == BusyPolarity::UcIdleHigh) {
    waitBusy(tag, /*allowWork=*/true);
    return;
  }
  if (_busyWaitSliceHook != nullptr || _busyWaitWork != nullptr) {
    const unsigned long graceStart = millis();
    while (readPin(_pins.busy) != 1 && millis() - graceStart < 20) {
      delayMicroseconds(200);
    }
    waitBusy(tag, /*allowWork=*/true);
    return;
  }
  if (!s_epdRefreshDone) {
    waitBusy(tag, /*allowWork=*/true);
    return;
  }

  const unsigned long start = millis();
  const auto busyGpio = static_cast<gpio_num_t>(_pins.busy);

  xSemaphoreTake(s_epdRefreshDone, 0);
  (void)gpio_install_isr_service(0);
  gpio_set_intr_type(busyGpio, GPIO_INTR_ANYEDGE);
  gpio_isr_handler_add(busyGpio, epdBusyIsr, nullptr);

  auto disarm = [&]() {
    gpio_isr_handler_remove(busyGpio);
    gpio_set_intr_type(busyGpio, GPIO_INTR_DISABLE);
  };

  bool sawWorking = readPin(_pins.busy) == 1;
  if (!sawWorking) {
    if (xSemaphoreTake(s_epdRefreshDone, pdMS_TO_TICKS(20)) != pdTRUE) {
      disarm();
      return;
    }
    sawWorking = readPin(_pins.busy) == 1;
    if (!sawWorking && readPin(_pins.busy) == 0) {
      disarm();
      return;
    }
  }

  while (readPin(_pins.busy) != 0) {
    if (xSemaphoreTake(s_epdRefreshDone, pdMS_TO_TICKS(30000)) != pdTRUE) break;
  }

  disarm();
  if (tag) {
    LOG_DBG("EPD", "Wait complete: %s (%lu ms)", tag, millis() - start);
  }
}

void EpdBus::sendPlane(const uint8_t ramCmd, const uint8_t* plane, const size_t len) {
  beginTxn();
  rawCmd(ramCmd);
  rawWriteBytes(plane, len);
  endTxn();
}

void EpdBus::fillPlane(const uint8_t ramCmd, const uint8_t fillByte, size_t len) {
  alignas(4) uint8_t chunk[512];
  memset(chunk, fillByte, sizeof(chunk));
  beginTxn();
  rawCmd(ramCmd);
  while (len > 0) {
    const size_t n = len > sizeof(chunk) ? sizeof(chunk) : len;
    rawWriteBytes(chunk, n);
    len -= n;
  }
  endTxn();
}

void EpdBus::sendPlaneFlipped(uint8_t ramCmd, const uint8_t* plane, uint16_t height, uint16_t widthBytes) {
  beginTxn();
  rawCmd(ramCmd);
  for (int y = static_cast<int>(height) - 1; y >= 0; y--) {
    rawWriteBytes(plane + static_cast<uint32_t>(y) * widthBytes, widthBytes);
  }
  endTxn();
}

void EpdBus::sendPlaneFlippedInverted(uint8_t ramCmd, const uint8_t* plane, uint16_t height, uint16_t widthBytes) {
  alignas(4) uint8_t chunk[128];
  beginTxn();
  rawCmd(ramCmd);
  for (int y = static_cast<int>(height) - 1; y >= 0; y--) {
    const uint8_t* row = plane + static_cast<uint32_t>(y) * widthBytes;
    uint16_t offset = 0;
    while (offset < widthBytes) {
      const uint16_t rem = static_cast<uint16_t>(widthBytes - offset);
      const uint16_t n = rem < sizeof(chunk) ? rem : static_cast<uint16_t>(sizeof(chunk));
      for (uint16_t i = 0; i < n; ++i) chunk[i] = static_cast<uint8_t>(~row[offset + i]);
      rawWriteBytes(chunk, n);
      offset = static_cast<uint16_t>(offset + n);
    }
  }
  endTxn();
}

}  // namespace freeink
