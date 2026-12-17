#include "update/SdUpdate.h"

#include <HalStorage.h>
#include <HalTime.h>
#include <Logging.h>
#include <Memory.h>
#include <esp_app_desc.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_rom_crc.h>
#include <mbedtls/sha256.h>
#include <spi_flash_mmap.h>

#include <cstring>

namespace {
constexpr size_t kChunk = 4096;
constexpr size_t kMinBytes = 64 * 1024;
constexpr size_t kHeader = 24;
constexpr size_t kSegHeader = 8;
constexpr size_t kShaTrailer = 32;
constexpr uint8_t kMagic = 0xE9;
constexpr uint8_t kChecksumSeed = 0xEF;
constexpr uint8_t kMaxSegments = 16;
constexpr uint32_t kAppDescMagic = ESP_APP_DESC_MAGIC_WORD;
constexpr size_t kAppDescSize = sizeof(esp_app_desc_t);
static_assert(kAppDescSize == 256, "esp_app_desc_t must be 256 bytes");
constexpr size_t kBlk = 64 * 1024;
constexpr uint32_t kOtaImgNew = 0;
constexpr uint32_t kOtaImgValid = 2;
constexpr uint32_t kOtaImgInvalid = 3;
constexpr uint32_t kOtaImgAborted = 4;

const char* gError = "invalid firmware";

void setError(const char* e) { gError = e ? e : "invalid firmware"; }

const esp_partition_t* nextSlot() { return esp_ota_get_next_update_partition(nullptr); }

size_t partitionLimit() {
  const esp_partition_t* dest = nextSlot();
  if (dest && dest->size > 0) {
    return dest->size;
  }
  return 0x640000;
}

uint16_t runningChipId() {
  static uint16_t cached = 0xFFFF;
  static bool ready = false;
  if (ready) {
    return cached;
  }
  ready = true;
  const esp_partition_t* run = esp_ota_get_running_partition();
  if (!run) {
    return cached;
  }
  uint16_t id = 0xFFFF;
  if (esp_partition_read(run, 12, &id, sizeof(id)) == ESP_OK) {
    cached = id;
  }
  return cached;
}

bool readExact(HalFile& file, void* dst, size_t n) {
  return file.read(dst, n) == static_cast<int>(n);
}

const char* checkImageHeader(const uint8_t header[kHeader], uint8_t* outSegCount = nullptr) {
  if (header[0] != kMagic) {
    return "not an ESP32 image";
  }
  uint16_t imageChip = 0;
  memcpy(&imageChip, header + 12, sizeof(imageChip));
  const uint16_t deviceChip = runningChipId();
  if (deviceChip != 0xFFFF && imageChip != deviceChip) {
    LOG_ERR("FW", "wrong chip image=0x%04X device=0x%04X", imageChip, deviceChip);
    return "wrong device";
  }
  const uint8_t segCount = header[1];
  if (segCount == 0 || segCount > kMaxSegments) {
    return "invalid firmware";
  }
  if (header[23] > 1) {
    LOG_ERR("FW", "invalid SHA256 flag (%u)", static_cast<unsigned>(header[23]));
    return "invalid firmware";
  }
  if (outSegCount) {
    *outSegCount = segCount;
  }
  return nullptr;
}

template <typename ReadFn>
bool feed(ReadFn& readFn, uint8_t* buf, size_t length, uint8_t* xorAccum, mbedtls_sha256_context* sha) {
  size_t remaining = length;
  while (remaining > 0) {
    const size_t want = remaining > kChunk ? kChunk : remaining;
    if (!readFn(buf, want)) {
      return false;
    }
    if (sha) {
      mbedtls_sha256_update(sha, buf, want);
    }
    if (xorAccum) {
      uint8_t acc = *xorAccum;
      for (size_t i = 0; i < want; ++i) {
        acc ^= buf[i];
      }
      *xorAccum = acc;
    }
    remaining -= want;
    feedLoopWDT();
  }
  return true;
}

struct __attribute__((packed)) OtaSelect {
  uint32_t otaSeq;
  uint8_t seqLabel[20];
  uint32_t otaState;
  uint32_t crc;
};
static_assert(sizeof(OtaSelect) == 32, "OtaSelect must be 32 bytes");

uint32_t seqCrc(uint32_t seq) {
  return esp_rom_crc32_le(UINT32_MAX, reinterpret_cast<const uint8_t*>(&seq), sizeof(seq));
}

bool switchBoot(const esp_partition_t* dest, const bool enableRollback) {
  if (!dest) {
    return false;
  }
  const size_t appCount = esp_ota_get_app_partition_count();
  if (appCount == 0 || appCount > 16) {
    LOG_ERR("FW", "invalid OTA app count %u", static_cast<unsigned>(appCount));
    return false;
  }
  const esp_partition_t* otadata =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, nullptr);
  if (!otadata || otadata->size < 2 * SPI_FLASH_SEC_SIZE) {
    LOG_ERR("FW", "otadata missing");
    return false;
  }

  OtaSelect slots[2] = {};
  if (esp_partition_read(otadata, 0, &slots[0], sizeof(OtaSelect)) != ESP_OK ||
      esp_partition_read(otadata, SPI_FLASH_SEC_SIZE, &slots[1], sizeof(OtaSelect)) != ESP_OK) {
    LOG_ERR("FW", "otadata read failed");
    return false;
  }

  int activeIdx = -1;
  uint32_t activeSeq = 0;
  for (int i = 0; i < 2; ++i) {
    if (slots[i].otaSeq == 0 || slots[i].otaSeq == 0xFFFFFFFFu) {
      continue;
    }
    if (slots[i].crc != seqCrc(slots[i].otaSeq)) {
      continue;
    }
    if (slots[i].otaState == kOtaImgInvalid || slots[i].otaState == kOtaImgAborted) {
      continue;
    }
    if (activeIdx < 0 || slots[i].otaSeq > activeSeq) {
      activeIdx = i;
      activeSeq = slots[i].otaSeq;
    }
  }

  const uint32_t destSub = static_cast<uint32_t>(dest->subtype);
  const uint32_t baseSub = static_cast<uint32_t>(ESP_PARTITION_SUBTYPE_APP_OTA_0);
  if (destSub < baseSub || (destSub - baseSub) >= appCount) {
    LOG_ERR("FW", "dest is not a valid OTA app");
    return false;
  }
  const uint32_t destIdx = destSub - baseSub;

  uint32_t newSeq = activeSeq + 1;
  while (((newSeq - 1u) % static_cast<uint32_t>(appCount)) != destIdx) {
    ++newSeq;
  }

  OtaSelect next = {};
  next.otaSeq = newSeq;
  memset(next.seqLabel, 0xFF, sizeof(next.seqLabel));
  // Only mark NEW (pending rollback verification) for yomu ESP-IDF images that
  // call esp_ota_mark_app_valid_cancel_rollback(). Third-party / Arduino /
  // stock images are marked VALID so a rollback bootloader never reverts them.
  next.otaState = enableRollback ? kOtaImgNew : kOtaImgValid;
  next.crc = seqCrc(next.otaSeq);

  const int targetSlot = (activeIdx == 0) ? 1 : 0;
  const size_t targetOff = static_cast<size_t>(targetSlot) * SPI_FLASH_SEC_SIZE;
  if (esp_partition_erase_range(otadata, targetOff, SPI_FLASH_SEC_SIZE) != ESP_OK ||
      esp_partition_write(otadata, targetOff, &next, sizeof(next)) != ESP_OK) {
    LOG_ERR("FW", "otadata write failed");
    return false;
  }
  LOG_INF("FW", "otadata seq=%u state=%u -> %s", static_cast<unsigned>(newSeq),
          static_cast<unsigned>(next.otaState), dest->label);
  return true;
}

sdUpdate::Check fail(sdUpdate::Check out, const char* error) {
  setError(error);
  out.ok = false;
  out.error = gError;
  return out;
}

template <typename ReadFn>
sdUpdate::Check validateImage(ReadFn& readFn, const size_t totalSize, const size_t limit, uint8_t* buf,
                              const char* readErr, uint8_t* outSha, bool* outIsYomuIdf = nullptr) {
  sdUpdate::Check out;
  out.size = totalSize;
  if (outIsYomuIdf) {
    *outIsYomuIdf = false;
  }
  if (out.size < kMinBytes) {
    return fail(out, "file too small");
  }
  if (out.size > limit) {
    return fail(out, "file too large");
  }

  uint8_t header[kHeader];
  if (!readFn(header, kHeader)) {
    return fail(out, readErr);
  }
  uint8_t segCount = 0;
  if (const char* hdrErr = checkImageHeader(header, &segCount)) {
    return fail(out, hdrErr);
  }
  const bool hasSha = header[23] == 1;

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  ScopedCleanup freeSha([&]() { mbedtls_sha256_free(&sha); });
  mbedtls_sha256_starts(&sha, 0);
  mbedtls_sha256_update(&sha, header, kHeader);

  uint8_t xorAccum = kChecksumSeed;
  size_t pos = kHeader;
  for (uint8_t i = 0; i < segCount; ++i) {
    if (kSegHeader > out.size - pos) {
      return fail(out, "invalid firmware");
    }
    uint8_t segHdr[kSegHeader];
    if (!readFn(segHdr, kSegHeader)) {
      return fail(out, readErr);
    }
    mbedtls_sha256_update(&sha, segHdr, kSegHeader);
    pos += kSegHeader;
    uint32_t dataLen = 0;
    memcpy(&dataLen, segHdr + 4, sizeof(dataLen));
    if (dataLen > out.size - pos) {
      return fail(out, "invalid firmware");
    }
    if (i == 0) {
      if (dataLen < kAppDescSize) {
        LOG_ERR("FW", "First segment too small for app desc (%u)", static_cast<unsigned>(dataLen));
        return fail(out, "invalid firmware");
      }
      esp_app_desc_t appDesc = {};
      if (!readFn(&appDesc, kAppDescSize)) {
        return fail(out, readErr);
      }
      if (appDesc.magic_word != kAppDescMagic) {
        LOG_ERR("FW", "Missing app desc magic (0x%08lX)", static_cast<unsigned long>(appDesc.magic_word));
        return fail(out, "invalid firmware");
      }
      if (outIsYomuIdf) {
        *outIsYomuIdf = strncmp(appDesc.project_name, "yomu", sizeof(appDesc.project_name)) == 0;
      }
      const auto* descBytes = reinterpret_cast<const uint8_t*>(&appDesc);
      mbedtls_sha256_update(&sha, descBytes, kAppDescSize);
      for (size_t b = 0; b < kAppDescSize; ++b) {
        xorAccum ^= descBytes[b];
      }
      pos += kAppDescSize;
      if (!feed(readFn, buf, dataLen - kAppDescSize, &xorAccum, &sha)) {
        return fail(out, readErr);
      }
      pos += dataLen - kAppDescSize;
    } else {
      if (!feed(readFn, buf, dataLen, &xorAccum, &sha)) {
        return fail(out, readErr);
      }
      pos += dataLen;
    }
  }

  const size_t padEnd = (pos + 16) & ~static_cast<size_t>(15);
  const size_t expected = padEnd + (hasSha ? kShaTrailer : 0);
  if (expected != out.size) {
    LOG_ERR("FW", "size mismatch expected=%u actual=%u", static_cast<unsigned>(expected),
            static_cast<unsigned>(out.size));
    return fail(out, "invalid firmware");
  }
  const size_t padLen = padEnd - pos;
  uint8_t padBuf[16];
  if (padLen == 0 || padLen > sizeof(padBuf) || !readFn(padBuf, padLen)) {
    return fail(out, "invalid firmware");
  }
  mbedtls_sha256_update(&sha, padBuf, padLen);
  if (xorAccum != padBuf[padLen - 1]) {
    LOG_ERR("FW", "checksum mismatch");
    return fail(out, "invalid firmware");
  }
  uint8_t computed[kShaTrailer];
  mbedtls_sha256_finish(&sha, computed);
  if (hasSha) {
    uint8_t stored[kShaTrailer];
    if (!readFn(stored, kShaTrailer) || memcmp(computed, stored, kShaTrailer) != 0) {
      LOG_ERR("FW", "SHA256 mismatch");
      return fail(out, "invalid firmware");
    }
  }
  if (outSha) {
    memcpy(outSha, computed, kShaTrailer);
  }
  setError("invalid firmware");
  out.ok = true;
  out.error = nullptr;
  return out;
}
}  // namespace

const char* sdUpdate::lastError() { return gError; }

sdUpdate::Check sdUpdate::inspect(const char* path) {
  Check out;
  if (!path || path[0] == '\0' || !Storage.exists(path)) {
    return fail(out, "file not found");
  }
  HalFile file;
  if (!Storage.openFileForRead("FW", path, file) || !file) {
    return fail(out, "could not open file");
  }
  // 4 KB chunk buffer: too large for stack and only needed during inspect/flash.
  auto buf = makeUniqueNoThrow<uint8_t[]>(kChunk);
  if (!buf) {
    LOG_ERR("FW", "OOM: %u B update buffer", static_cast<unsigned>(kChunk));
    return fail(out, "out of memory");
  }
  auto readFile = [&](void* dst, const size_t n) { return readExact(file, dst, n); };
  return validateImage(readFile, file.fileSize(), partitionLimit(), buf.get(), "could not read file", nullptr);
}

bool sdUpdate::flash(const char* path) {
  setError("write failed");
  if (!path || path[0] == '\0' || !Storage.exists(path)) {
    setError("file not found");
    return false;
  }

  const esp_partition_t* dest = nextSlot();
  if (!dest || dest == esp_ota_get_running_partition()) {
    LOG_ERR("FW", "no next OTA slot");
    setError("write failed");
    return false;
  }

  // 4 KB chunk buffer: too large for stack and only needed during inspect/flash.
  auto buf = makeUniqueNoThrow<uint8_t[]>(kChunk);
  if (!buf) {
    LOG_ERR("FW", "OOM: %u B update buffer", static_cast<unsigned>(kChunk));
    setError("out of memory");
    return false;
  }

  HalFile file;
  if (!Storage.openFileForRead("FW", path, file) || !file) {
    LOG_ERR("FW", "Open failed %s", path);
    setError("could not open file");
    return false;
  }
  const size_t totalSize = file.fileSize();
  if (totalSize < kMinBytes) {
    setError("file too small");
    return false;
  }
  if (totalSize > dest->size) {
    setError("file too large");
    return false;
  }

  // Fast pre-erase check of image header and app descriptor before erasing dest.
  uint8_t prefix[kHeader + kSegHeader + sizeof(uint32_t)];
  if (!readExact(file, prefix, sizeof(prefix))) {
    setError("could not read file");
    return false;
  }
  if (const char* hdrErr = checkImageHeader(prefix)) {
    setError(hdrErr);
    return false;
  }
  uint32_t seg0Len = 0;
  uint32_t appMagic = 0;
  memcpy(&seg0Len, prefix + kHeader + 4, sizeof(seg0Len));
  memcpy(&appMagic, prefix + kHeader + kSegHeader, sizeof(appMagic));
  if (seg0Len < kAppDescSize || seg0Len > totalSize - (kHeader + kSegHeader) || appMagic != kAppDescMagic) {
    LOG_ERR("FW", "Invalid app desc in prefix (len=%u magic=0x%08lX)", static_cast<unsigned>(seg0Len),
            static_cast<unsigned long>(appMagic));
    setError("invalid firmware");
    return false;
  }
  if (!file.seek(0)) {
    setError("could not read file");
    return false;
  }

  mbedtls_sha256_context streamSha;
  mbedtls_sha256_init(&streamSha);
  ScopedCleanup freeStreamSha([&]() { mbedtls_sha256_free(&streamSha); });
  mbedtls_sha256_starts(&streamSha, 0);

  const bool hasSha = prefix[23] == 1;
  const size_t payloadBytes = hasSha ? (totalSize - kShaTrailer) : totalSize;
  LOG_INF("FW", "Flashing %s (%u bytes) -> %s", path, static_cast<unsigned>(totalSize), dest->label);
  size_t pos = 0;
  size_t erased = 0;
  while (pos < totalSize) {
    if (pos >= erased) {
      size_t eraseLen = dest->size - pos;
      if (eraseLen > kBlk) {
        eraseLen = kBlk;
      }
      eraseLen = (eraseLen + SPI_FLASH_SEC_SIZE - 1) & ~(SPI_FLASH_SEC_SIZE - 1);
      if (eraseLen > dest->size - pos) {
        eraseLen = dest->size - pos;
      }
      if (esp_partition_erase_range(dest, pos, eraseLen) != ESP_OK) {
        LOG_ERR("FW", "erase @%u failed", static_cast<unsigned>(pos));
        setError("write failed");
        return false;
      }
      erased = pos + eraseLen;
    }
    const size_t want = (totalSize - pos > kChunk) ? kChunk : (totalSize - pos);
    if (!readExact(file, buf.get(), want)) {
      LOG_ERR("FW", "Short read at %u", static_cast<unsigned>(pos));
      setError("could not read file");
      return false;
    }
    if (pos < payloadBytes) {
      const size_t hashLen = (pos + want <= payloadBytes) ? want : (payloadBytes - pos);
      mbedtls_sha256_update(&streamSha, buf.get(), hashLen);
    }
    if (esp_partition_write(dest, pos, buf.get(), want) != ESP_OK) {
      LOG_ERR("FW", "write @%u failed", static_cast<unsigned>(pos));
      setError("write failed");
      return false;
    }
    pos += want;
    feedLoopWDT();
    delay(1);
  }
  file.close();

  uint8_t streamDigest[kShaTrailer];
  mbedtls_sha256_finish(&streamSha, streamDigest);

  // Read back the flashed partition and verify structure, checksum, trailer SHA-256,
  // and match against the streamed bytes before switching the OTA boot slot.
  size_t readOff = 0;
  auto readFlash = [&](void* dst, const size_t n) -> bool {
    if (n > totalSize - readOff) {
      return false;
    }
    if (esp_partition_read(dest, readOff, dst, n) != ESP_OK) {
      return false;
    }
    readOff += n;
    return true;
  };
  uint8_t flashDigest[kShaTrailer];
  bool targetIsYomuIdf = false;
  const Check verified =
      validateImage(readFlash, totalSize, dest->size, buf.get(), "write failed", flashDigest, &targetIsYomuIdf);
  if (!verified.ok) {
    LOG_ERR("FW", "Flash read-back verify failed: %s", verified.error ? verified.error : "");
    return false;
  }
  if (memcmp(flashDigest, streamDigest, kShaTrailer) != 0) {
    LOG_ERR("FW", "Flash read-back SHA256 mismatch");
    setError("write failed");
    return false;
  }

  if (!switchBoot(dest, targetIsYomuIdf)) {
    setError("write failed");
    return false;
  }
  LOG_INF("FW", "Flash ok");
  return true;
}
