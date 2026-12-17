#include "HalStorage.h"

#include <Logging.h>
#include <Memory.h>
#include <SDCardManager.h>

#include <cassert>

#define SDCard SDCardManager::getInstance()

HalStorage HalStorage::instance;

HalStorage::HalStorage() {
  storageMutex = xSemaphoreCreateRecursiveMutex();
  assert(storageMutex != nullptr);
}

bool HalStorage::begin() { return SDCard.begin(); }

bool HalStorage::ready() const { return SDCard.ready(); }

class HalStorage::StorageLock {
 public:
  StorageLock() { xSemaphoreTakeRecursive(HalStorage::getInstance().storageMutex, portMAX_DELAY); }
  ~StorageLock() { xSemaphoreGiveRecursive(HalStorage::getInstance().storageMutex); }
};

#define HAL_STORAGE_WRAPPED_CALL(method, ...) \
  HalStorage::StorageLock lock;               \
  return SDCard.method(__VA_ARGS__);

size_t HalStorage::readFileToBuffer(const char* path, char* buffer, size_t bufferSize, size_t maxBytes) {
  HAL_STORAGE_WRAPPED_CALL(readFileToBuffer, path, buffer, bufferSize, maxBytes);
}

bool HalStorage::ensureDirectoryExists(const char* path) { HAL_STORAGE_WRAPPED_CALL(ensureDirectoryExists, path); }

class HalFile::Impl {
 public:
  explicit Impl(FsFile&& fsFile) : file(std::move(fsFile)) {}
  ~Impl() {
    HalStorage::StorageLock lock;
    file.close();
  }
  FsFile file;
};

HalFile::HalFile() = default;
HalFile::HalFile(std::unique_ptr<Impl> impl) : impl(std::move(impl)) {}
HalFile::~HalFile() = default;
HalFile::HalFile(HalFile&&) = default;
HalFile& HalFile::operator=(HalFile&&) = default;

HalFile HalStorage::open(const char* path, const oflag_t oflag) {
  StorageLock lock;
  FsFile fsFile = SDCard.open(path, oflag);
  if (!fsFile) {
    return HalFile();
  }
  auto impl = makeUniqueNoThrow<HalFile::Impl>(std::move(fsFile));
  if (!impl) {
    LOG_ERR("SD", "OOM allocating HalFile::Impl (%zu B)", sizeof(HalFile::Impl));
    fsFile.close();
    return HalFile();
  }
  return HalFile(std::move(impl));
}

bool HalStorage::mkdir(const char* path, const bool pFlag) { HAL_STORAGE_WRAPPED_CALL(mkdir, path, pFlag); }
bool HalStorage::exists(const char* path) { HAL_STORAGE_WRAPPED_CALL(exists, path); }
bool HalStorage::remove(const char* path) { HAL_STORAGE_WRAPPED_CALL(remove, path); }
bool HalStorage::rename(const char* oldPath, const char* newPath) {
  HAL_STORAGE_WRAPPED_CALL(rename, oldPath, newPath);
}
bool HalStorage::rmdir(const char* path) { HAL_STORAGE_WRAPPED_CALL(rmdir, path); }

bool HalStorage::freeBytes(uint64_t* out) {
  StorageLock lock;
  return SDCard.freeBytes(out);
}

bool HalStorage::recoverCard(uint8_t* errorBefore) {
  StorageLock lock;
  return SDCard.recoverCard(errorBefore);
}

bool HalStorage::openFileForRead(const char* moduleName, const char* path, HalFile& file) {
  StorageLock lock;
  FsFile fsFile;
  if (!SDCard.openFileForRead(moduleName, path, fsFile)) {
    file = HalFile();
    return false;
  }
  auto impl = makeUniqueNoThrow<HalFile::Impl>(std::move(fsFile));
  if (!impl) {
    LOG_ERR(moduleName, "OOM allocating HalFile::Impl (%zu B)", sizeof(HalFile::Impl));
    fsFile.close();
    file = HalFile();
    return false;
  }
  file = HalFile(std::move(impl));
  return true;
}

bool HalStorage::openFileForRead(const char* moduleName, const std::string& path, HalFile& file) {
  return openFileForRead(moduleName, path.c_str(), file);
}

bool HalStorage::openFileForWrite(const char* moduleName, const char* path, HalFile& file) {
  StorageLock lock;
  FsFile fsFile;
  if (!SDCard.openFileForWrite(moduleName, path, fsFile)) {
    file = HalFile();
    return false;
  }
  auto impl = makeUniqueNoThrow<HalFile::Impl>(std::move(fsFile));
  if (!impl) {
    LOG_ERR(moduleName, "OOM allocating HalFile::Impl (%zu B)", sizeof(HalFile::Impl));
    fsFile.close();
    file = HalFile();
    return false;
  }
  file = HalFile(std::move(impl));
  return true;
}

bool HalStorage::openFileForWrite(const char* moduleName, const std::string& path, HalFile& file) {
  return openFileForWrite(moduleName, path.c_str(), file);
}

bool HalStorage::removeDir(const char* path) { HAL_STORAGE_WRAPPED_CALL(removeDir, path); }

#define HAL_FILE_WRAPPED_CALL(method, ...) \
  HalStorage::StorageLock lock;            \
  assert(impl != nullptr);                 \
  return impl->file.method(__VA_ARGS__);

#define HAL_FILE_FORWARD_CALL(method, ...) \
  assert(impl != nullptr);                 \
  return impl->file.method(__VA_ARGS__);

void HalFile::flush() { HAL_FILE_WRAPPED_CALL(flush, ); }
bool HalFile::sync() {
  if (!impl) {
    return false;
  }
  HAL_FILE_WRAPPED_CALL(sync, );
}
size_t HalFile::getName(char* name, size_t len) { HAL_FILE_WRAPPED_CALL(getName, name, len); }
size_t HalFile::size() { HAL_FILE_FORWARD_CALL(size, ); }
size_t HalFile::fileSize() { HAL_FILE_FORWARD_CALL(fileSize, ); }
uint64_t HalFile::fileSize64() { HAL_FILE_FORWARD_CALL(fileSize, ); }
bool HalFile::seek(size_t pos) { HAL_FILE_WRAPPED_CALL(seekSet, pos); }
bool HalFile::seek64(uint64_t pos) { HAL_FILE_WRAPPED_CALL(seekSet, pos); }
bool HalFile::probeContiguous() {
  HalStorage::StorageLock lock;
  assert(impl != nullptr);
  uint32_t bgn = 0;
  uint32_t end = 0;
  return impl->file.contiguousRange(&bgn, &end);
}
bool HalFile::getPos(uint64_t* position, uint32_t* cluster) {
  HalStorage::StorageLock lock;
  assert(impl != nullptr && position && cluster);
  fspos_t pos{};
  impl->file.fgetpos(&pos);
  *position = pos.position;
  *cluster = pos.cluster;
  return pos.cluster != 0;
}
void HalFile::setPos(const uint64_t position, const uint32_t cluster) {
  HalStorage::StorageLock lock;
  assert(impl != nullptr);
  fspos_t pos;
  pos.position = position;
  pos.cluster = cluster;
  impl->file.fsetpos(&pos);
}
bool HalFile::seekCur(int64_t offset) { HAL_FILE_WRAPPED_CALL(seekCur, offset); }
bool HalFile::seekSet(size_t offset) { HAL_FILE_WRAPPED_CALL(seekSet, offset); }
bool HalFile::preAllocate(uint64_t length) { HAL_FILE_WRAPPED_CALL(preAllocate, length); }
bool HalFile::truncate(uint64_t length) { HAL_FILE_WRAPPED_CALL(truncate, length); }
int HalFile::available() const { HAL_FILE_WRAPPED_CALL(available, ); }
size_t HalFile::position() const { HAL_FILE_WRAPPED_CALL(position, ); }
int HalFile::read(void* buf, size_t count) { HAL_FILE_WRAPPED_CALL(read, buf, count); }
int HalFile::read() { HAL_FILE_WRAPPED_CALL(read, ); }
size_t HalFile::write(const uint8_t* buf, size_t count) { HAL_FILE_WRAPPED_CALL(write, buf, count); }
size_t HalFile::write(const void* buf, size_t count) { HAL_FILE_WRAPPED_CALL(write, buf, count); }
size_t HalFile::write(uint8_t b) { HAL_FILE_WRAPPED_CALL(write, b); }
void HalFile::clearWriteError() {
  if (!impl) {
    return;
  }
  HalStorage::StorageLock lock;
  impl->file.clearWriteError();
}
bool HalFile::rename(const char* newPath) { HAL_FILE_WRAPPED_CALL(rename, newPath); }
bool HalFile::isDirectory() const { HAL_FILE_FORWARD_CALL(isDirectory, ); }
void HalFile::rewindDirectory() { HAL_FILE_WRAPPED_CALL(rewindDirectory, ); }
bool HalFile::close() {
  if (impl == nullptr) {
    return true;
  }
  HAL_FILE_WRAPPED_CALL(close, );
}
HalFile HalFile::openNextFile() {
  HalStorage::StorageLock lock;
  assert(impl != nullptr);
  FsFile next = impl->file.openNextFile();
  if (!next) {
    return HalFile();
  }
  auto nextImpl = makeUniqueNoThrow<Impl>(std::move(next));
  if (!nextImpl) {
    LOG_ERR("SD", "OOM allocating HalFile::Impl (%zu B)", sizeof(Impl));
    next.close();
    return HalFile();
  }
  return HalFile(std::move(nextImpl));
}
bool HalFile::isOpen() const { return impl != nullptr && impl->file.isOpen(); }
HalFile::operator bool() const { return isOpen(); }
