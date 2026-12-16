#pragma once

// Native ESP-IDF SDMMC block device for SdFat on Xteink X4 Classic (1-bit SDMMC).
// Needs SdFat built with -DUSE_BLOCK_DEVICE_INTERFACE=1.

#ifndef SS
#define SS 0
#endif
#include <SdFat.h>

#include <cstddef>
#include <cstdint>

namespace freeink {

class SdmmcBlockDevice : public FsBlockDeviceInterface {
 public:
  SdmmcBlockDevice() = default;
  ~SdmmcBlockDevice() override { end(); }

  bool begin();
  void end() override;

  bool isBusy() override { return false; }
  bool readSector(Sector_t sector, uint8_t* dst) override { return readSectors(sector, dst, 1); }
  bool readSectors(Sector_t sector, uint8_t* dst, size_t ns) override;
  Sector_t sectorCount() override;
  bool syncDevice() override { return true; }
  bool writeSector(Sector_t sector, const uint8_t* src) override { return writeSectors(sector, src, 1); }
  bool writeSectors(Sector_t sector, const uint8_t* src, size_t ns) override;

 private:
  static constexpr size_t kSectorSize = 512;
  static constexpr size_t kMaxTransferSectors = 8;

  void* _card = nullptr;  // sdmmc_card_t*
  uint8_t* _dmaBuffer = nullptr;
};

}  // namespace freeink
