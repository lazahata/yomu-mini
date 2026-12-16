#include "SDCardManager.h"

#include <HalTime.h>
#include <Logging.h>

#include <algorithm>
#include <new>

#include "SdmmcBlockDevice.h"

// SdFat requires these symbols when built with ENABLE_ARDUINO_FEATURES=0 even
// when only FsVolume + FsBlockDeviceInterface is used.
void sdCsInit(const SdCsPin_t /*pin*/) {}
void sdCsWrite(const SdCsPin_t /*pin*/, const bool /*level*/) {}

SDCardManager SDCardManager::instance;

bool SDCardManager::begin() {
  if (initialized) return true;

  if (_dev) {
    _dev->end();
  } else {
    _dev = new (std::nothrow) freeink::SdmmcBlockDevice();
    if (!_dev) {
      LOG_ERR("SD", "SDMMC block-device allocation failed");
      return false;
    }
  }
  if (!_dev->begin()) {
    LOG_ERR("SD", "SDMMC init failed");
    initialized = false;
    cachedTotalBytes = 0;
    cachedUsedBytesValid = false;
    return false;
  }
  if (!_vol.begin(_dev)) {
    LOG_ERR("SD", "SDMMC volume mount failed");
    initialized = false;
    cachedTotalBytes = 0;
    cachedUsedBytesValid = false;
    return false;
  }
  LOG_INF("SD", "SDMMC card mounted");
  initialized = true;
  cachedTotalBytes = static_cast<uint64_t>(_vol.clusterCount()) * _vol.bytesPerCluster();
  cachedUsedBytesValid = false;
  return true;
}

size_t SDCardManager::readFileToBuffer(const char* path, char* buffer, const size_t bufferSize,
                                       const size_t maxBytes) {
  if (!buffer || bufferSize == 0) return 0;
  if (!initialized) {
    LOG_ERR("SD", "not initialized; cannot read file");
    buffer[0] = '\0';
    return 0;
  }

  FsFile f;
  if (!openFileForRead("SD", path, f)) {
    buffer[0] = '\0';
    return 0;
  }

  const size_t maxToRead = (maxBytes == 0) ? (bufferSize - 1) : std::min(maxBytes, bufferSize - 1);
  size_t total = 0;
  while (f.available() && total < maxToRead) {
    constexpr size_t chunk = 64;
    const size_t want = maxToRead - total;
    const size_t readLen = (want < chunk) ? want : chunk;
    const int r = f.read(buffer + total, readLen);
    if (r > 0) {
      total += static_cast<size_t>(r);
    } else {
      break;
    }
  }

  buffer[total] = '\0';
  f.close();
  return total;
}

bool SDCardManager::ensureDirectoryExists(const char* path) {
  if (!initialized) {
    LOG_ERR("SD", "not initialized; cannot create directory");
    return false;
  }

  if (_vol.exists(path)) {
    FsFile dir = _vol.open(path);
    if (dir && dir.isDirectory()) {
      dir.close();
      return true;
    }
    dir.close();
  }

  if (_vol.mkdir(path)) {
    return true;
  }
  LOG_ERR("SD", "Failed to create directory: %s", path);
  return false;
}

bool SDCardManager::openFileForRead(const char* moduleName, const char* path, FsFile& file) {
  file = _vol.open(path, O_RDONLY);
  if (!file) {
    LOG_DBG(moduleName, "Failed to open file for reading: %s", path);
    return false;
  }
  return true;
}

bool SDCardManager::openFileForRead(const char* moduleName, const std::string& path, FsFile& file) {
  return openFileForRead(moduleName, path.c_str(), file);
}

bool SDCardManager::openFileForWrite(const char* moduleName, const char* path, FsFile& file) {
  file = _vol.open(path, O_RDWR | O_CREAT | O_TRUNC);
  if (!file) {
    LOG_ERR(moduleName, "Failed to open file for writing: %s", path);
    return false;
  }
  return true;
}

bool SDCardManager::openFileForWrite(const char* moduleName, const std::string& path, FsFile& file) {
  return openFileForWrite(moduleName, path.c_str(), file);
}

bool SDCardManager::freeBytes(uint64_t* out) {
  if (!initialized || !out) {
    return false;
  }
  const int32_t freeClusters = _vol.freeClusterCount();
  if (freeClusters < 0) {
    return false;
  }
  *out = static_cast<uint64_t>(freeClusters) * _vol.bytesPerCluster();
  return true;
}

bool SDCardManager::recoverCard(uint8_t* errorBefore) {
  if (errorBefore) {
    *errorBefore = 0;
  }
  return true;
}

uint64_t SDCardManager::sdUsedBytes() {
  if (!initialized) return 0;
  const uint32_t now = static_cast<uint32_t>(millis());
  if (!cachedUsedBytesValid || (now - cachedUsedBytesAt) >= USED_BYTES_CACHE_TTL_MS) {
    const int32_t freeClusters = _vol.freeClusterCount();
    const uint64_t clusterCount = _vol.clusterCount();
    if (freeClusters < 0) {
      cachedUsedBytes = 0;
    } else {
      const uint64_t cappedFree = (static_cast<uint64_t>(freeClusters) > clusterCount)
                                      ? clusterCount
                                      : static_cast<uint64_t>(freeClusters);
      cachedUsedBytes = (clusterCount - cappedFree) * _vol.bytesPerCluster();
    }
    cachedUsedBytesValid = true;
    cachedUsedBytesAt = now;
  }
  return cachedUsedBytes;
}

bool SDCardManager::removeDir(const char* path) {
  auto dir = _vol.open(path);
  if (!dir || !dir.isDirectory()) {
    return false;
  }

  auto file = dir.openNextFile();
  char name[256];
  while (file) {
    std::string filePath = path;
    if (filePath.empty() || filePath.back() != '/') {
      filePath += '/';
    }
    file.getName(name, sizeof(name));
    filePath += name;

    if (file.isDirectory()) {
      if (!removeDir(filePath.c_str())) {
        return false;
      }
    } else {
      if (!_vol.remove(filePath.c_str())) {
        return false;
      }
    }
    file = dir.openNextFile();
  }

  return _vol.rmdir(path);
}
