#include "SDCardManager.h"

#include <Logging.h>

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
    return false;
  }
  if (!_vol.begin(_dev)) {
    LOG_ERR("SD", "SDMMC volume mount failed");
    initialized = false;
    return false;
  }
  LOG_INF("SD", "SDMMC card mounted");
  initialized = true;
  return true;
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
