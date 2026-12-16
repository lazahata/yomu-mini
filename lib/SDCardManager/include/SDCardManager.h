#pragma once

// X4 Classic SD card manager (singleton): SdFat FsVolume on native ESP-IDF 1-bit SDMMC.

#ifndef SS
#define SS 0
#endif
#include <SdFat.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace freeink {
class SdmmcBlockDevice;
}

class SDCardManager {
 public:
  SDCardManager() = default;
  bool begin();
  bool ready() const { return initialized; }

  uint64_t sdTotalBytes() const { return cachedTotalBytes; }
  uint64_t sdUsedBytes();
  bool freeBytes(uint64_t* out);
  bool recoverCard(uint8_t* errorBefore);

  size_t readFileToBuffer(const char* path, char* buffer, size_t bufferSize, size_t maxBytes = 0);
  bool ensureDirectoryExists(const char* path);

  FsFile open(const char* path, const oflag_t oflag = O_RDONLY) { return _vol.open(path, oflag); }
  bool mkdir(const char* path, const bool pFlag = true) { return _vol.mkdir(path, pFlag); }
  bool exists(const char* path) { return _vol.exists(path); }
  bool remove(const char* path) { return _vol.remove(path); }
  bool rmdir(const char* path) { return _vol.rmdir(path); }
  bool rename(const char* path, const char* newPath) { return _vol.rename(path, newPath); }

  bool openFileForRead(const char* moduleName, const char* path, FsFile& file);
  bool openFileForRead(const char* moduleName, const std::string& path, FsFile& file);
  bool openFileForWrite(const char* moduleName, const char* path, FsFile& file);
  bool openFileForWrite(const char* moduleName, const std::string& path, FsFile& file);
  bool removeDir(const char* path);

  static SDCardManager& getInstance() { return instance; }

 private:
  static SDCardManager instance;

  bool initialized = false;
  static constexpr uint32_t USED_BYTES_CACHE_TTL_MS = 20000;
  uint64_t cachedTotalBytes = 0;
  uint64_t cachedUsedBytes = 0;
  uint32_t cachedUsedBytesAt = 0;
  bool cachedUsedBytesValid = false;

  FsVolume _vol;
  freeink::SdmmcBlockDevice* _dev = nullptr;  // owned, created in begin()
};

#define SdMan SDCardManager::getInstance()
