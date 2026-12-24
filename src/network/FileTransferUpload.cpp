#include "network/FileTransferServer.h"

#include <HalTime.h>
#include <Logging.h>
#include <Memory.h>
#include <esp_system.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "app/BookCache.h"
#include "app/ReadingFont.h"
#include "app/SdLog.h"
#include "network/FileTransferDetail.h"
#include "network/HttpServer.h"

void FileTransferServer::installUploadHandler() {
  HttpServer::RawHandler handler;
  handler.onStart = [this]() { return handleUploadStart(); };
  handler.onWrite = [this](const uint8_t* data, const size_t len) { return handleUploadChunk(data, len); };
  handler.onEnd = [this](const uint64_t totalBytes) { handleUploadEnd(totalBytes); };
  handler.onAbort = [this]() { handleUploadAbort(); };
  handler.onRespond = [this]() { sendUploadResponse(); };
  server->onRaw("/upload", HttpMethod::Post, std::move(handler));
}

void FileTransferServer::writeUploadBytes(const uint8_t* data, size_t len) {
  if (!upload.success || !upload.file || !len) {
    return;
  }
  // A failed FatFile::write returns 0 even when it already advanced the file
  // position. Remember the size from before the call and seek back to retry.
  // The card is often still inside a multi-block write; stop that before the
  // seek, or the retry times out the same way.
  const uint64_t at = upload.file.fileSize64();
  upload.lastWriteMs = 0;
  for (int attempt = 1; attempt <= 2; ++attempt) {
    if (attempt > 1) {
      uint8_t sdErr = 0;
      Storage.recoverCard(&sdErr);
      LOG_ERR("XFER", "SD write err 0x%02X", sdErr);
      upload.file.clearWriteError();
      xfer::pumpNetwork();
      if (!upload.file.seek64(at)) {
        LOG_ERR("XFER", "Could not retry SD write at %llu", static_cast<unsigned long long>(at));
        upload.success = false;
        upload.statusCode = 503;
        return;
      }
    }
    const uint32_t startedMs = millis();
    const size_t written = upload.file.write(data, len);
    const uint32_t tookMs = millis() - startedMs;
    if (tookMs > upload.lastWriteMs) {
      upload.lastWriteMs = tookMs;
    }
    if (written == len) {
      return;
    }
    LOG_ERR("XFER", "Short upload write (%u of %u) at %llu attempt %d", static_cast<unsigned>(written),
            static_cast<unsigned>(len), static_cast<unsigned long long>(at), attempt);
  }
  Storage.recoverCard(nullptr);
  upload.success = false;
  upload.statusCode = 503;
}

namespace {
constexpr uint32_t kUploadMetaMagic = 0x324D5055u;  // "UPM2"
constexpr uint32_t kUploadMetaFlagHasTotalCrc = 1u;

struct UploadMeta {
  uint32_t magic = kUploadMetaMagic;
  uint32_t flags = 0;
  uint32_t totalCrc = 0;
  uint32_t reserved = 0;
  uint64_t totalSize = 0;
  uint64_t received = 0;
};

constexpr uint64_t kFreeSpaceHeadroom = 64ull * 1024;

bool hasSpaceForUpload(const std::string& partial, const uint64_t total) {
  uint64_t freeBytes = 0;
  xfer::pumpNetwork();
  if (!Storage.freeBytes(&freeBytes)) {
    return true;
  }
  xfer::pumpNetwork();
  uint64_t existingPart = 0;
  {
    HalFile part = Storage.open(partial.c_str(), O_RDONLY);
    if (part && !part.isDirectory()) {
      existingPart = part.fileSize64();
    }
  }
  const uint64_t needed = total > existingPart ? (total - existingPart) : 0;
  return freeBytes >= needed + kFreeSpaceHeadroom;
}

bool readUploadMeta(const char* metaPath, UploadMeta& out) {
  HalFile mf;
  if (!Storage.openFileForRead("XFER", metaPath, mf)) {
    return false;
  }
  if (mf.read(&out, sizeof(out)) != static_cast<int>(sizeof(out))) {
    return false;
  }
  return out.magic == kUploadMetaMagic;
}

bool rewindFileTo(HalFile& file, const uint64_t offset) {
  for (int attempt = 1; attempt <= 3; ++attempt) {
    uint8_t sdErr = 0;
    Storage.recoverCard(&sdErr);
    file.clearWriteError();
    if (attempt > 1) {
      xfer::pumpNetwork();
      delay(50);
    }
    if (file.truncate(offset) && file.seek64(offset)) {
      file.flush();
      xfer::pumpNetwork();
      return true;
    }
    LOG_ERR("XFER", "Could not rewind partial to %llu attempt %d (sd 0x%02X)",
            static_cast<unsigned long long>(offset), attempt, sdErr);
  }
  return false;
}
}  // namespace

void FileTransferServer::writeUploadMeta() const {
  if (upload.metaPath.empty()) {
    return;
  }
  UploadMeta m{};
  m.flags = upload.hasTotalCrc ? kUploadMetaFlagHasTotalCrc : 0u;
  m.totalCrc = upload.hasTotalCrc ? upload.expectTotalCrc : 0u;
  m.totalSize = upload.totalSize;
  m.received = upload.received;
  HalFile f;
  if (Storage.openFileForWrite("XFER", upload.metaPath.c_str(), f)) {
    if (f.write(&m, sizeof(m)) == sizeof(m)) {
      (void)f.sync();
    }
  }
}

void FileTransferServer::resetUpload(bool removePartial) {
  upload.writeBufferPos = 0;
  upload.preallocatedSize = 0;
  upload.received = 0;
  upload.chunkGot = 0;
  upload.chunkExpected = 0;
  upload.chunkOffset = 0;
  upload.resumeOffset = 0;
  upload.totalSize = 0;
  upload.chunkOpen = false;
  upload.lastChunk = false;
  upload.hasChunkCrc = false;
  upload.hasTotalCrc = false;
  upload.expectChunkCrc = 0;
  upload.runningChunkCrc = 0xFFFFFFFFu;
  upload.expectTotalCrc = 0;
  upload.success = false;
  upload.statusCode = 500;
  const std::string partial = upload.partialPath;
  const std::string meta = upload.metaPath;
  Storage.recoverCard(nullptr);
  upload.file = HalFile();
  if (removePartial) {
    if (!partial.empty()) {
      Storage.remove(partial.c_str());
    }
    if (!meta.empty()) {
      Storage.remove(meta.c_str());
    }
    upload.partialPath.clear();
    upload.metaPath.clear();
    upload.destPath.clear();
  }
}

void FileTransferServer::failFinalization(const int code) {
  resetUpload(true);
  upload.success = false;
  upload.statusCode = code;
  upload.resumeOffset = 0;
}

void FileTransferServer::finishFailedChunk() {
  if (upload.statusCode == 200) {
    upload.statusCode = 500;
  }
  const bool rewound = rollbackChunk();
  if (upload.statusCode == 422) {
    if (rewound) {
      upload.resumeOffset = upload.chunkOffset;
    } else {
      failFinalization(409);
      return;
    }
  }
  // freeClusterCount walks the whole FAT with no yield. A short write that
  // returned in under two seconds is a stuck transfer, not a full card.
  if (upload.statusCode == 503 && rewound && upload.lastWriteMs >= 2000) {
    const uint64_t need = upload.totalSize > upload.chunkOffset ? upload.totalSize - upload.chunkOffset : 0;
    uint64_t freeB = 0;
    xfer::pumpNetwork();
    const bool gotFree = Storage.freeBytes(&freeB);
    xfer::pumpNetwork();
    if (gotFree) {
      LOG_ERR("XFER", "SD free %llu KB, need %llu KB", static_cast<unsigned long long>(freeB / 1024),
              static_cast<unsigned long long>(need / 1024));
      if (freeB < need) {
        upload.statusCode = 507;
      }
    } else {
      LOG_ERR("XFER", "Could not read SD free space");
    }
  }
  if (upload.statusCode == 503) {
    LOG_INF("XFER", "Page will resend slice at %llu", static_cast<unsigned long long>(upload.chunkOffset));
  }
  upload.chunkOpen = false;
}

void FileTransferServer::flushWriteBuffer() {
  if (upload.writeBufferPos == 0 || !upload.writeBuffer) {
    return;
  }
  writeUploadBytes(upload.writeBuffer.get(), upload.writeBufferPos);
  upload.writeBufferPos = 0;
  // The SD write just ran with lwIP blocked. Let the radio ACK before the next one.
  xfer::pumpNetwork();
}

bool FileTransferServer::rewindPartial(uint64_t offset) {
  if (!upload.file) {
    return false;
  }
  if (rewindFileTo(upload.file, offset)) {
    upload.received = offset;
    upload.preallocatedSize = 0;
    return true;
  }
  // Keep the handle and the prefix length. Closing now would let SdFat mark
  // itself idle while the card is still in the multi-block write, and the
  // resend would then treat a failed directory read as a missing partial.
  upload.preallocatedSize = 0;
  return false;
}

bool FileTransferServer::commitPartial() {
  const std::string partial = upload.partialPath;
  const uint64_t expect = upload.received;
  auto reject = [&](const char* why) {
    LOG_ERR("XFER", "%s %s (%llu bytes)", why, partial.c_str(), static_cast<unsigned long long>(expect));
    failFinalization(409);
  };
  if (!upload.file.sync()) {
    reject("Could not sync");
    return false;
  }
  upload.file = HalFile();
  xfer::pumpNetwork();

  HalFile check;
  if (!Storage.openFileForRead("XFER", partial.c_str(), check)) {
    reject("Could not reopen");
    return false;
  }
  const uint64_t sz = check.fileSize64();
  if (sz != expect) {
    LOG_ERR("XFER", "Partial size %llu, expected %llu", static_cast<unsigned long long>(sz),
            static_cast<unsigned long long>(expect));
    check = HalFile();
    reject("Size mismatch");
    return false;
  }
  std::unique_ptr<uint8_t[]> scratch;
  uint8_t* buf = upload.writeBuffer.get();
  size_t bufCap = UploadState::kWriteBufferSize;
  if (!buf) {
    // 1 KB fallback verify buffer when persistent 4 KB buffer is unavailable.
    scratch = makeUniqueNoThrow<uint8_t[]>(1024);
    buf = scratch.get();
    bufCap = 1024;
  }
  if (!buf) {
    LOG_ERR("XFER", "OOM: verify buffer (1024 bytes)");
    check = HalFile();
    reject("OOM");
    return false;
  }

  uint8_t tail[1024]{};
  uint32_t tailN = 0;
  if (upload.hasTotalCrc) {
    // Full on-card readback CRC-32 verification before publishing.
    uint32_t crc = 0xFFFFFFFFu;
    uint64_t done = 0;
    uint32_t sincePump = 0;
    while (done < sz) {
      const uint64_t rem = sz - done;
      const size_t want = rem < bufCap ? static_cast<size_t>(rem) : bufCap;
      int got = check.read(buf, want);
      if (got <= 0) {
        Storage.recoverCard(nullptr);
        check = HalFile();
        if (!Storage.openFileForRead("XFER", partial.c_str(), check) || !check.seek64(done)) {
          reject("Verify reread failed");
          return false;
        }
        got = check.read(buf, want);
        if (got <= 0) {
          check = HalFile();
          reject("Verify read failed");
          return false;
        }
      }
      const uint32_t n = static_cast<uint32_t>(got);
      crc = xfer::crc32Update(crc, buf, n);
      // Maintain rolling last-1024 bytes for EPUB EOCD verification.
      if (n >= sizeof(tail)) {
        memcpy(tail, buf + (n - sizeof(tail)), sizeof(tail));
        tailN = sizeof(tail);
      } else if (tailN + n <= sizeof(tail)) {
        memcpy(tail + tailN, buf, n);
        tailN += n;
      } else {
        const uint32_t drop = tailN + n - static_cast<uint32_t>(sizeof(tail));
        memmove(tail, tail + drop, tailN - drop);
        memcpy(tail + (tailN - drop), buf, n);
        tailN = sizeof(tail);
      }
      done += n;
      sincePump += n;
      if (sincePump >= 16384) {
        xfer::pumpNetwork();
        sincePump = 0;
      }
    }
    const uint32_t actualCrc = crc ^ 0xFFFFFFFFu;
    if (actualCrc != upload.expectTotalCrc) {
      LOG_ERR("XFER", "On-card CRC mismatch got=%08lx want=%08lx", static_cast<unsigned long>(actualCrc),
              static_cast<unsigned long>(upload.expectTotalCrc));
      check = HalFile();
      reject("CRC mismatch");
      return false;
    }
  } else {
    tailN = sz < sizeof(tail) ? static_cast<uint32_t>(sz) : static_cast<uint32_t>(sizeof(tail));
    const uint64_t tailOff = sz - tailN;
    bool got = check.seek64(tailOff) && check.read(tail, tailN) == static_cast<int>(tailN);
    if (!got) {
      Storage.recoverCard(nullptr);
      check = HalFile();
      if (!Storage.openFileForRead("XFER", partial.c_str(), check)) {
        reject("Could not reread");
        return false;
      }
      got = check.seek64(tailOff) && check.read(tail, tailN) == static_cast<int>(tailN);
    }
    if (!got) {
      check = HalFile();
      reject("End unreadable");
      return false;
    }
  }

  const char* leaf = xfer::basenameOf(upload.destPath.c_str());
  const size_t leafN = strlen(leaf);
  if (xfer::endsWithIgnoreCase(leaf, leafN, ".epub") && !xfer::tailHasEocd(tail, tailN)) {
    check = HalFile();
    reject("EPUB has no end marker");
    return false;
  }
  check = HalFile();
  return true;
}

bool FileTransferServer::rollbackChunk() {
  upload.writeBufferPos = 0;
  upload.chunkGot = 0;
  if (!upload.file) {
    upload.received = upload.chunkOffset;
    upload.preallocatedSize = 0;
    return true;
  }
  return rewindPartial(upload.chunkOffset);
}

bool FileTransferServer::openPartial(const std::string& dest, const uint64_t offset, const uint64_t total,
                                     const uint64_t chunkLen, const bool hasTotalCrc, const uint32_t expectTotalCrc) {
  const std::string partial = dest + ".partial";
  const std::string metaPath = partial + ".meta";

  if (offset == 0) {
    if (Storage.exists(dest.c_str())) {
      HalFile existing = Storage.open(dest.c_str());
      const bool isDir = existing && existing.isDirectory();
      existing = HalFile();
      if (isDir) {
        LOG_ERR("XFER", "Upload destination is a directory: %s", dest.c_str());
        upload.statusCode = 400;
        return false;
      }
    }
    if (upload.file && upload.partialPath == partial) {
      Storage.recoverCard(nullptr);
      upload.file = HalFile();
      upload.received = 0;
      upload.preallocatedSize = 0;
    }
    if (total > 0 && !hasSpaceForUpload(partial, total)) {
      LOG_ERR("XFER", "Not enough space for %s (%llu bytes)", dest.c_str(), static_cast<unsigned long long>(total));
      upload.statusCode = 507;
      return false;
    }
    xfer::pumpNetwork();
    HalFile newFile;
    if (!Storage.openFileForWrite("XFER", partial.c_str(), newFile)) {
      uint8_t sdErr = 0;
      Storage.recoverCard(&sdErr);
      if (!Storage.openFileForWrite("XFER", partial.c_str(), newFile)) {
        LOG_ERR("XFER", "Failed to create %s (sd 0x%02X)", partial.c_str(), sdErr);
        upload.statusCode = 500;
        return false;
      }
    }
    Storage.remove(metaPath.c_str());
    if (upload.file) {
      Storage.recoverCard(nullptr);
      upload.file.flush();
      xfer::pumpNetwork();
      upload.file = HalFile();
    }
    upload.file = std::move(newFile);
    upload.received = 0;
    upload.preallocatedSize = 0;
    // A full-file preAllocate of a large book or font stalls SPI long enough
    // to leave the card mid-FAT-update. Only small files get one extent.
    if (total > 0 && total <= xfer::kMaxPreallocateBytes) {
      xfer::pumpNetwork();
      if (upload.file.preAllocate(total)) {
        upload.preallocatedSize = total;
        LOG_INF("XFER", "preAllocate %llu bytes", static_cast<unsigned long long>(total));
      } else {
        LOG_ERR("XFER", "preAllocate %llu failed", static_cast<unsigned long long>(total));
      }
    }
  } else if (upload.file && upload.partialPath == partial) {
    if (upload.totalSize != total || upload.hasTotalCrc != hasTotalCrc ||
        (hasTotalCrc && upload.expectTotalCrc != expectTotalCrc)) {
      LOG_ERR("XFER", "Upload metadata mismatch for %s", dest.c_str());
      upload.statusCode = 409;
      upload.resumeOffset = 0;
      return false;
    }
    if (upload.received == offset) {
      // A no-op when the handle is already there. seekSet rejects past EOF.
      if (!upload.file.seek64(offset)) {
        Storage.recoverCard(nullptr);
        if (!upload.file.seek64(offset)) {
          LOG_ERR("XFER", "Could not seek %s", partial.c_str());
          upload.statusCode = 503;
          return false;
        }
      }
    } else if (offset < upload.received) {
      // The browser did not see the previous 200 and is rewriting this slice.
      if (!rewindPartial(offset)) {
        upload.statusCode = 503;
        return false;
      }
    } else {
      LOG_ERR("XFER", "Upload gap off=%llu have=%llu", static_cast<unsigned long long>(offset),
              static_cast<unsigned long long>(upload.received));
      upload.statusCode = 409;
      upload.resumeOffset = upload.received;
      return false;
    }
  } else {
    // Stop a stuck multi-block write before the directory/meta read. A wedged
    // card fails that read, which looks like a missing partial and makes the
    // page throw away the prefix.
    uint8_t sdErr = 0;
    Storage.recoverCard(&sdErr);
    UploadMeta meta{};
    if (!readUploadMeta(metaPath.c_str(), meta)) {
      LOG_ERR("XFER", "No valid upload meta for %s at %llu", dest.c_str(), static_cast<unsigned long long>(offset));
      upload.statusCode = 409;
      upload.resumeOffset = 0;
      return false;
    }
    const bool metaHasCrc = (meta.flags & kUploadMetaFlagHasTotalCrc) != 0;
    if (meta.totalSize != total || metaHasCrc != hasTotalCrc || (hasTotalCrc && meta.totalCrc != expectTotalCrc)) {
      LOG_ERR("XFER", "Partial meta mismatch for %s", dest.c_str());
      upload.statusCode = 409;
      upload.resumeOffset = 0;
      return false;
    }
    if (offset > meta.received) {
      LOG_ERR("XFER", "Resume offset %llu past verified %llu", static_cast<unsigned long long>(offset),
              static_cast<unsigned long long>(meta.received));
      upload.statusCode = 409;
      upload.resumeOffset = meta.received;
      return false;
    }
    if (!Storage.exists(partial.c_str())) {
      LOG_ERR("XFER", "No partial for %s at %llu (sd 0x%02X)", dest.c_str(), static_cast<unsigned long long>(offset),
              sdErr);
      upload.statusCode = 409;
      upload.resumeOffset = 0;
      return false;
    }
    HalFile newFile = Storage.open(partial.c_str(), O_RDWR);
    if (!newFile) {
      Storage.recoverCard(nullptr);
      newFile = Storage.open(partial.c_str(), O_RDWR);
    }
    if (!newFile) {
      LOG_ERR("XFER", "Failed to open %s", partial.c_str());
      upload.statusCode = 500;
      return false;
    }
    const uint64_t sz = newFile.fileSize64();
    if (offset > sz) {
      LOG_ERR("XFER", "Partial shorter than %llu", static_cast<unsigned long long>(offset));
      upload.statusCode = 409;
      upload.resumeOffset = 0;
      return false;
    }
    if (offset < sz) {
      if (!rewindFileTo(newFile, offset)) {
        upload.statusCode = 503;
        return false;
      }
    } else if (!newFile.seek64(offset)) {
      Storage.recoverCard(nullptr);
      if (!newFile.seek64(offset)) {
        LOG_ERR("XFER", "Could not seek %s", partial.c_str());
        upload.statusCode = 503;
        return false;
      }
    }
    if (upload.file) {
      Storage.recoverCard(nullptr);
      upload.file.flush();
      xfer::pumpNetwork();
      upload.file = HalFile();
    }
    upload.file = std::move(newFile);
    upload.received = offset;
    upload.preallocatedSize = 0;
    xfer::pumpNetwork();
  }

  upload.destPath = dest;
  upload.partialPath = partial;
  upload.metaPath = metaPath;
  upload.totalSize = total;
  upload.hasTotalCrc = hasTotalCrc;
  upload.expectTotalCrc = hasTotalCrc ? expectTotalCrc : 0u;
  upload.chunkOffset = offset;
  upload.chunkExpected = chunkLen;
  upload.chunkGot = 0;
  upload.resumeOffset = offset;
  upload.writeBufferPos = 0;
  upload.lastChunk = offset + chunkLen >= total;
  upload.success = true;
  upload.statusCode = 200;
  upload.chunkOpen = true;
  xfer::pumpNetwork();
  return true;
}

bool FileTransferServer::handleUploadStart() {
  upload.success = false;
  upload.chunkOpen = false;
  upload.chunkGot = 0;
  upload.writeBufferPos = 0;
  upload.resumeOffset = 0;
  upload.hasChunkCrc = false;
  upload.expectChunkCrc = 0;
  upload.runningChunkCrc = 0xFFFFFFFFu;
  upload.statusCode = 500;

  if (!isSameOrigin()) {
    upload.statusCode = 403;
    return false;
  }

  std::string dir;
  std::string name;
  if (!HttpServer::urlDecode(server->header("X-File-Path"), dir, /*decodePlus=*/false) ||
      !HttpServer::urlDecode(server->header("X-File-Name"), name, /*decodePlus=*/false)) {
    LOG_ERR("XFER", "Bad encoded upload header");
    upload.statusCode = 400;
    return false;
  }
  if (name.empty()) {
    LOG_ERR("XFER", "Upload missing X-File-Name header");
    upload.statusCode = 400;
    return false;
  }
  std::string dest;
  if (!xfer::resolveUploadDest(dir.c_str(), name.c_str(), dest)) {
    LOG_ERR("XFER", "Bad upload name");
    upload.statusCode = 400;
    return false;
  }

  const std::string offRaw = server->header("X-Upload-Offset");
  const std::string totalRaw = server->header("X-Upload-Total");
  const bool hasOff = !offRaw.empty();
  const bool hasTotal = !totalRaw.empty();
  const int64_t contentLength = server->contentLength();
  if (contentLength < 0 || hasOff != hasTotal) {
    LOG_ERR("XFER", "Bad upload headers");
    upload.statusCode = 400;
    return false;
  }
  uint64_t offset = 0;
  uint64_t total = static_cast<uint64_t>(contentLength);
  if (hasOff) {
    if (!xfer::parseU64(offRaw.c_str(), offset) || !xfer::parseU64(totalRaw.c_str(), total)) {
      LOG_ERR("XFER", "Bad upload range");
      upload.statusCode = 400;
      return false;
    }
  }
  const uint64_t chunkLen = static_cast<uint64_t>(contentLength);
  if (chunkLen > UINT64_MAX - offset || offset + chunkLen > total) {
    LOG_ERR("XFER", "Upload range past end");
    upload.statusCode = 400;
    return false;
  }
  bool reqHasChunkCrc = false;
  uint32_t reqExpectChunkCrc = 0;
  bool reqHasTotalCrc = false;
  uint32_t reqExpectTotalCrc = 0;
  const std::string chunkCrcRaw = server->header("X-Chunk-Crc");
  const std::string totalCrcRaw = server->header("X-Upload-Crc");
  if (!chunkCrcRaw.empty()) {
    if (!xfer::parseHexU32(chunkCrcRaw.c_str(), reqExpectChunkCrc)) {
      LOG_ERR("XFER", "Bad X-Chunk-Crc");
      upload.statusCode = 400;
      return false;
    }
    reqHasChunkCrc = true;
  }
  if (!totalCrcRaw.empty()) {
    if (!xfer::parseHexU32(totalCrcRaw.c_str(), reqExpectTotalCrc)) {
      LOG_ERR("XFER", "Bad X-Upload-Crc");
      upload.statusCode = 400;
      return false;
    }
    reqHasTotalCrc = true;
  }
  if (!openPartial(dest, offset, total, chunkLen, reqHasTotalCrc, reqExpectTotalCrc)) {
    return false;
  }
  upload.hasChunkCrc = reqHasChunkCrc;
  upload.expectChunkCrc = reqExpectChunkCrc;
  upload.runningChunkCrc = 0xFFFFFFFFu;
  LOG_INF("XFER", "Upload %s off=%llu len=%llu total=%llu", upload.destPath.c_str(),
          static_cast<unsigned long long>(offset), static_cast<unsigned long long>(chunkLen),
          static_cast<unsigned long long>(total));
  return true;
}

bool FileTransferServer::handleUploadChunk(const uint8_t* data, size_t len) {
  if (!upload.chunkOpen || !upload.success || !upload.file) {
    return false;
  }
  if (!len) {
    return true;
  }
  if (upload.chunkGot > upload.chunkExpected || len > upload.chunkExpected - upload.chunkGot) {
    LOG_ERR("XFER", "Upload chunk exceeds Content-Length");
    upload.success = false;
    upload.statusCode = 400;
    finishFailedChunk();
    return false;
  }
  if (upload.hasChunkCrc) {
    upload.runningChunkCrc = xfer::crc32Update(upload.runningChunkCrc, data, len);
  }
  if (!upload.writeBuffer) {
    writeUploadBytes(data, len);
    if (!upload.success) {
      finishFailedChunk();
      return false;
    }
    upload.chunkGot += len;
    xfer::pumpNetwork();
    return true;
  }
  size_t offset = 0;
  while (offset < len) {
    const size_t space = UploadState::kWriteBufferSize - upload.writeBufferPos;
    const size_t chunk = std::min(space, len - offset);
    memcpy(upload.writeBuffer.get() + upload.writeBufferPos, data + offset, chunk);
    upload.writeBufferPos += chunk;
    offset += chunk;
    if (upload.writeBufferPos == UploadState::kWriteBufferSize) {
      flushWriteBuffer();
      if (!upload.success) {
        finishFailedChunk();
        return false;
      }
    }
  }
  upload.chunkGot += len;
  return true;
}

void FileTransferServer::handleUploadEnd(uint64_t totalBytes) {
  if (!upload.chunkOpen) {
    return;
  }
  if (upload.success) {
    flushWriteBuffer();
  }
  if (upload.success && (upload.chunkGot != upload.chunkExpected || totalBytes != upload.chunkExpected)) {
    LOG_ERR("XFER", "Short upload body");
    upload.success = false;
  }
  if (upload.success && upload.hasChunkCrc && (upload.runningChunkCrc ^ 0xFFFFFFFFu) != upload.expectChunkCrc) {
    LOG_ERR("XFER", "Chunk CRC mismatch at %llu got=%08lx want=%08lx",
            static_cast<unsigned long long>(upload.chunkOffset),
            static_cast<unsigned long>(upload.runningChunkCrc ^ 0xFFFFFFFFu),
            static_cast<unsigned long>(upload.expectChunkCrc));
    upload.success = false;
    upload.statusCode = 422;
  }
  if (!upload.success) {
    finishFailedChunk();
    return;
  }

  upload.received = upload.chunkOffset + upload.chunkGot;
  upload.chunkOpen = false;
  if (!upload.lastChunk) {
    upload.file.flush();
    writeUploadMeta();
    xfer::pumpNetwork();
    LOG_INF("XFER", "Chunk %llu/%llu %s", static_cast<unsigned long long>(upload.received),
            static_cast<unsigned long long>(upload.totalSize), upload.destPath.c_str());
    return;
  }
  if (upload.received != upload.totalSize) {
    LOG_ERR("XFER", "Upload ended at %llu of %llu", static_cast<unsigned long long>(upload.received),
            static_cast<unsigned long long>(upload.totalSize));
    failFinalization(500);
    return;
  }
  if (upload.preallocatedSize > upload.received && !upload.file.truncate(upload.received)) {
    LOG_ERR("XFER", "Could not trim %s", upload.partialPath.c_str());
    failFinalization(500);
    return;
  }
  // A write() that returned can still leave a directory size the card cannot
  // seek. Do not rename until the end of the partial reads back.
  if (!commitPartial()) {
    return;
  }

  const std::string bakPath = upload.destPath + ".partial.bak";
  bool backedUp = false;
  if (Storage.exists(upload.destPath.c_str())) {
    HalFile existing = Storage.open(upload.destPath.c_str());
    const bool destIsDir = existing && existing.isDirectory();
    existing = HalFile();
    if (destIsDir) {
      LOG_ERR("XFER", "Upload destination is a directory: %s", upload.destPath.c_str());
      failFinalization(400);
      return;
    }
    Storage.remove(bakPath.c_str());
    if (Storage.rename(upload.destPath.c_str(), bakPath.c_str())) {
      backedUp = true;
    } else if (!Storage.remove(upload.destPath.c_str())) {
      LOG_ERR("XFER", "Could not replace %s", upload.destPath.c_str());
      failFinalization(500);
      return;
    }
  }
  if (!Storage.rename(upload.partialPath.c_str(), upload.destPath.c_str())) {
    LOG_ERR("XFER", "Could not rename %s", upload.partialPath.c_str());
    if (backedUp && !Storage.rename(bakPath.c_str(), upload.destPath.c_str())) {
      LOG_ERR("XFER", "Could not restore %s", upload.destPath.c_str());
    }
    failFinalization(500);
    return;
  }
  if (backedUp) {
    Storage.remove(bakPath.c_str());
  }
  if (!upload.metaPath.empty()) {
    Storage.remove(upload.metaPath.c_str());
    upload.metaPath.clear();
  }
  upload.partialPath.clear();
  upload.preallocatedSize = 0;

  const char* leaf = xfer::basenameOf(upload.destPath.c_str());
  // A newly uploaded face stays unselected until the reader picks it.
  if (!ReadingFont::isFontFilename(leaf)) {
    BookCache::removeFor(upload.destPath.c_str());
  }
  LOG_INF("XFER", "Uploaded %s (%llu bytes)", upload.destPath.c_str(),
          static_cast<unsigned long long>(upload.received));
  if (Storage.ready()) {
    sdlog::setDeferred(false);
    sdlog::flush();
    sdlog::setDeferred(true);
  }
  xfer::pumpNetwork();
}

void FileTransferServer::handleUploadAbort() {
  LOG_ERR("XFER", "Slice stalled at %llu of %s (free %u), partial kept",
          static_cast<unsigned long long>(upload.chunkOffset), upload.destPath.c_str(),
          static_cast<unsigned>(esp_get_free_heap_size()));
  if (!upload.chunkOpen) {
    upload.success = false;
    return;
  }
  rollbackChunk();
  upload.chunkOpen = false;
  upload.success = false;
  if (upload.statusCode == 200) {
    upload.statusCode = 500;
  }
}

void FileTransferServer::handleUploadCancel() {
  if (!isSameOrigin()) {
    server->send(403, "text/plain", "Forbidden");
    return;
  }
  const std::string dir = server->hasArg("path") ? server->arg("path") : "";
  const std::string name = server->hasArg("name") ? server->arg("name") : "";
  std::string dest;
  if (!xfer::resolveUploadDest(dir.c_str(), name.c_str(), dest)) {
    server->send(400, "text/plain", "Bad path");
    return;
  }
  const std::string partial = dest + ".partial";
  const std::string meta = partial + ".meta";
  if (upload.partialPath == partial) {
    resetUpload(true);
  } else {
    Storage.remove(partial.c_str());
    Storage.remove(meta.c_str());
  }
  server->send(200, "text/plain", "OK");
}

void FileTransferServer::handleUploadStatus() const {
  const std::string dir = server->hasArg("path") ? server->arg("path") : "";
  const std::string name = server->hasArg("name") ? server->arg("name") : "";
  uint64_t size = 0;
  uint32_t crc = 0;
  std::string dest;
  if (!server->hasArg("size") || !server->hasArg("crc") || !xfer::parseU64(server->arg("size").c_str(), size) ||
      !xfer::parseHexU32(server->arg("crc").c_str(), crc) || !xfer::resolveUploadDest(dir.c_str(), name.c_str(), dest)) {
    server->send(200, "application/json", "{\"resume\":0}");
    return;
  }
  const std::string partial = dest + ".partial";
  const std::string metaPath = partial + ".meta";
  uint64_t resume = 0;
  UploadMeta m{};
  if (readUploadMeta(metaPath.c_str(), m) && (m.flags & kUploadMetaFlagHasTotalCrc) != 0 && m.totalSize == size &&
      m.totalCrc == crc && m.received > 0 && m.received < size) {
    HalFile pf;
    if (Storage.openFileForRead("XFER", partial.c_str(), pf) && pf.fileSize64() >= m.received) {
      resume = m.received;
    }
  }
  char json[64];
  snprintf(json, sizeof(json), "{\"resume\":%llu}", static_cast<unsigned long long>(resume));
  server->send(200, "application/json", json);
}

void FileTransferServer::sendUploadResponse() const {
  if (upload.success) {
    if (!upload.lastChunk) {
      server->send(200, "text/plain", "OK");
      return;
    }
    std::string msg;
    const char* leaf = xfer::basenameOf(upload.destPath.c_str());
    if (ReadingFont::isFontFilename(leaf)) {
      msg = "Font installed: ";
      msg += leaf;
    } else {
      msg = "File uploaded successfully: ";
      msg += leaf;
    }
    server->send(200, "text/plain", msg.c_str());
    return;
  }
  // 503: the slice failed and the prefix is still on the card. Dropping the
  // connection without a response makes the page resend this slice.
  if (upload.statusCode == 503) {
    return;
  }
  if (upload.statusCode == 422) {
    char json[64];
    snprintf(json, sizeof(json), "{\"retry\":true,\"resume\":%llu}",
             static_cast<unsigned long long>(upload.resumeOffset));
    server->send(422, "application/json", json);
    return;
  }
  if (upload.statusCode == 409) {
    char json[64];
    snprintf(json, sizeof(json), "{\"retry\":false,\"resume\":%llu}",
             static_cast<unsigned long long>(upload.resumeOffset));
    server->send(409, "application/json", json);
    return;
  }
  switch (upload.statusCode) {
    case 400:
      server->send(400, "text/plain", "Bad upload");
      return;
    case 403:
      server->send(403, "text/plain", "Forbidden");
      return;
    case 507:
      server->send(507, "text/plain", "SD card full");
      return;
    default:
      server->send(500, "text/plain", "Upload failed");
      return;
  }
}
