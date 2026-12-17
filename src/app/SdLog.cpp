#include "app/SdLog.h"

#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalTime.h>
#include <Logging.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>

#include <cstdio>
#include <cstring>

#include "app/Settings.h"

namespace {
constexpr size_t kCap = 1024;
constexpr size_t kFlushAt = 768;
constexpr uint64_t kRollAt = 64ull * 1024;
constexpr unsigned long kPollMs = 2000;

portMUX_TYPE sdLogMux = portMUX_INITIALIZER_UNLOCKED;

char logPath[32];
char rolledPath[32];
char buf[kCap];
char flushBuf[kCap];
size_t len = 0;
bool ready = false;
bool inFlush = false;
bool lastFlushFailed = false;
bool deferred = false;
unsigned long lastFlushMs = 0;

bool contains(const char* line, const char* needle) { return line && strstr(line, needle) != nullptr; }

bool skipForCard(const char* line) {
  return contains(line, "] [PERF] ") || contains(line, "] [TS] gly ") || contains(line, "] [TS] perf ");
}

void writeBuffer(const bool force = false) {
  const unsigned long now = millis();
  size_t toWrite = 0;
  portENTER_CRITICAL(&sdLogMux);
  if (!ready || len == 0 || inFlush) {
    portEXIT_CRITICAL(&sdLogMux);
    return;
  }
  // After an SD open/write failure, respect kPollMs even on urgent ERR calls
  // so a dead/absent card cannot stall the main loop on every log line.
  if (!force && lastFlushFailed && (now - lastFlushMs) < kPollMs) {
    portEXIT_CRITICAL(&sdLogMux);
    return;
  }
  inFlush = true;
  toWrite = len;
  memcpy(flushBuf, buf, toWrite);
  len = 0;
  portEXIT_CRITICAL(&sdLogMux);

  HalPowerManager::Lock powerLock;
  size_t wrote = 0;
  bool failed = true;

  HalFile file = Storage.open(logPath, O_RDWR | O_CREAT | O_AT_END);
  if (file && file.fileSize64() > kRollAt) {
    file.close();
    Storage.remove(rolledPath);
    if (Storage.rename(logPath, rolledPath)) {
      file = Storage.open(logPath, O_RDWR | O_CREAT | O_AT_END);
    } else {
      // Rename failed: truncate in place rather than growing unboundedly.
      file = Storage.open(logPath, O_RDWR | O_CREAT | O_TRUNC);
    }
  }
  if (file) {
    const uint64_t size = file.fileSize64();
    if (size > 0) {
      file.seek64(size);
    }
    wrote = file.write(flushBuf, toWrite);
    const bool synced = file.sync();
    file.close();
    failed = (wrote < toWrite) || !synced;
  }

  const unsigned long doneMs = millis();
  portENTER_CRITICAL(&sdLogMux);
  if (wrote < toWrite) {
    const size_t rem = toWrite - wrote;
    const size_t room = kCap - len;
    const size_t keep = rem < room ? rem : room;
    if (keep > 0) {
      if (len > 0) {
        memmove(buf + keep, buf, len);
      }
      memcpy(buf, flushBuf + wrote, keep);
      len += keep;
    }
  }
  lastFlushFailed = failed;
  lastFlushMs = doneMs;
  inFlush = false;
  portEXIT_CRITICAL(&sdLogMux);
}

void onLog(const char* line, const bool urgent) {
  if (!line || skipForCard(line)) {
    return;
  }
  const size_t n = strnlen(line, 256);
  if (n == 0) {
    return;
  }
  const bool isXfer = contains(line, "] [XFER] ");

  bool needPreFlush = false;
  portENTER_CRITICAL(&sdLogMux);
  if (!ready || inFlush) {
    portEXIT_CRITICAL(&sdLogMux);
    return;
  }
  if (len + n > kCap) {
    if (deferred) {
      portEXIT_CRITICAL(&sdLogMux);
      return;
    }
    needPreFlush = true;
  }
  portEXIT_CRITICAL(&sdLogMux);

  if (needPreFlush) {
    writeBuffer();
  }

  bool needPostFlush = false;
  portENTER_CRITICAL(&sdLogMux);
  if (!ready || inFlush || len + n > kCap) {
    portEXIT_CRITICAL(&sdLogMux);
    return;
  }
  memcpy(buf + len, line, n);
  len += n;
  needPostFlush = !deferred && (urgent || isXfer || len >= kFlushAt);
  portEXIT_CRITICAL(&sdLogMux);

  if (needPostFlush) {
    writeBuffer();
  }
}
}  // namespace

namespace sdlog {
void begin() {
  portENTER_CRITICAL(&sdLogMux);
  const bool alreadyReady = ready;
  portEXIT_CRITICAL(&sdLogMux);
  if (alreadyReady) {
    return;
  }
  if (snprintf(logPath, sizeof(logPath), "%s/log.txt", Settings::kDir) >= static_cast<int>(sizeof(logPath)) ||
      snprintf(rolledPath, sizeof(rolledPath), "%s/log.1.txt", Settings::kDir) >=
          static_cast<int>(sizeof(rolledPath))) {
    return;
  }
  Storage.ensureDirectoryExists(Settings::kDir);
  setLogSink(onLog);
  const unsigned long now = millis();
  portENTER_CRITICAL(&sdLogMux);
  lastFlushMs = now;
  ready = true;
  portEXIT_CRITICAL(&sdLogMux);
}

void flush() { writeBuffer(true); }

void setDeferred(const bool d) {
  portENTER_CRITICAL(&sdLogMux);
  deferred = d;
  portEXIT_CRITICAL(&sdLogMux);
}

void poll() {
  const unsigned long now = millis();
  bool shouldFlush = false;
  portENTER_CRITICAL(&sdLogMux);
  shouldFlush = ready && !deferred && len > 0 && !inFlush && (now - lastFlushMs >= kPollMs);
  portEXIT_CRITICAL(&sdLogMux);
  if (shouldFlush) {
    writeBuffer();
  }
}
}  // namespace sdlog
