#include "SdmmcBlockDevice.h"

#include <HalTime.h>
#include <Logging.h>
#include <X4cPins.h>
#include <driver/gpio.h>
#include <driver/sdmmc_host.h>
#include <esp_heap_caps.h>
#include <sdmmc_cmd.h>

#include <cstdlib>
#include <cstring>

namespace freeink {

bool SdmmcBlockDevice::begin() {
  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  host.max_freq_khz = SDMMC_FREQ_DEFAULT;  // 40 MHz

  sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
  slot.width = x4c::kSdmmcWidth;
  slot.clk = static_cast<gpio_num_t>(x4c::kSdmmcClk);
  slot.cmd = static_cast<gpio_num_t>(x4c::kSdmmcCmd);
  slot.d0 = static_cast<gpio_num_t>(x4c::kSdmmcD0);
  slot.d1 = GPIO_NUM_NC;
  slot.d2 = GPIO_NUM_NC;
  slot.d3 = GPIO_NUM_NC;
  slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

  if (sdmmc_host_init() != ESP_OK) return false;
  if (sdmmc_host_init_slot(host.slot, &slot) != ESP_OK) {
    sdmmc_host_deinit();
    return false;
  }

  auto* card = static_cast<sdmmc_card_t*>(malloc(sizeof(sdmmc_card_t)));
  if (!card) {
    sdmmc_host_deinit();
    return false;
  }

  // Active-LOW SD enable (GPIO6 on X4 Classic): pulse HIGH->LOW before each
  // attempt and leave LOW while mounted.
  const auto sdPwr = static_cast<gpio_num_t>(x4c::kSdPowerPin);
  gpio_hold_dis(sdPwr);
  gpio_config_t pwrCfg{};
  pwrCfg.pin_bit_mask = 1ULL << x4c::kSdPowerPin;
  pwrCfg.mode = GPIO_MODE_OUTPUT;
  gpio_config(&pwrCfg);

  // 4 KiB DMA-capable bounce buffer in internal RAM (SdFat caches may live in PSRAM).
  _dmaBuffer = static_cast<uint8_t*>(
      heap_caps_malloc(kSectorSize * kMaxTransferSectors, MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
  if (!_dmaBuffer) {
    free(card);
    sdmmc_host_deinit();
    return false;
  }

  esp_err_t mountErr = ESP_FAIL;
  for (int attempt = 0; attempt < 4; attempt++) {
    feedLoopWDT();
    gpio_set_level(sdPwr, 1);
    delay(80);
    gpio_set_level(sdPwr, 0);
    delay(120);

    memset(card, 0, sizeof(*card));
    esp_err_t e = sdmmc_card_init(&host, card);
    if (e != ESP_OK && card->csd.capacity == 0) {
      mountErr = e;
      continue;
    }
    e = sdmmc_read_sectors(card, _dmaBuffer, 0, 1);
    mountErr = e;
    if (e == ESP_OK) break;
  }
  if (mountErr != ESP_OK) {
    LOG_ERR("SD", "SDMMC mount failed after retries: %s", esp_err_to_name(mountErr));
    heap_caps_free(_dmaBuffer);
    _dmaBuffer = nullptr;
    free(card);
    sdmmc_host_deinit();
    return false;
  }
  _card = card;
  return true;
}

void SdmmcBlockDevice::end() {
  if (_card) {
    free(_card);
    _card = nullptr;
    sdmmc_host_deinit();
  }
  if (_dmaBuffer) {
    heap_caps_free(_dmaBuffer);
    _dmaBuffer = nullptr;
  }
}

bool SdmmcBlockDevice::readSectors(Sector_t sector, uint8_t* dst, size_t ns) {
  if (!_card || !_dmaBuffer || !dst || ns == 0) return false;
  while (ns > 0) {
    feedLoopWDT();
    const size_t count = ns > kMaxTransferSectors ? kMaxTransferSectors : ns;
    const size_t bytes = count * kSectorSize;
    if (sdmmc_read_sectors(static_cast<sdmmc_card_t*>(_card), _dmaBuffer, sector, count) != ESP_OK) return false;
    memcpy(dst, _dmaBuffer, bytes);
    sector += count;
    dst += bytes;
    ns -= count;
  }
  return true;
}

bool SdmmcBlockDevice::writeSectors(Sector_t sector, const uint8_t* src, size_t ns) {
  if (!_card || !_dmaBuffer || !src || ns == 0) return false;
  while (ns > 0) {
    feedLoopWDT();
    const size_t count = ns > kMaxTransferSectors ? kMaxTransferSectors : ns;
    const size_t bytes = count * kSectorSize;
    memcpy(_dmaBuffer, src, bytes);
    if (sdmmc_write_sectors(static_cast<sdmmc_card_t*>(_card), _dmaBuffer, sector, count) != ESP_OK) return false;
    sector += count;
    src += bytes;
    ns -= count;
  }
  return true;
}

Sector_t SdmmcBlockDevice::sectorCount() {
  return _card ? static_cast<Sector_t>(static_cast<sdmmc_card_t*>(_card)->csd.capacity) : 0;
}

}  // namespace freeink
