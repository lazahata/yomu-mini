#include "Logging.h"

#include <esp_attr.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <hal/usb_serial_jtag_ll.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#define MAX_ENTRY_LEN 256
#define MAX_LOG_LINES 16

// Simple ring buffer log, useful for error reporting when we encounter a crash
RTC_NOINIT_ATTR char logMessages[MAX_LOG_LINES][MAX_ENTRY_LEN];
RTC_NOINIT_ATTR size_t logHead = 0;
// Magic word written alongside logHead to detect uninitialized RTC memory.
// RTC_NOINIT_ATTR is not zeroed on cold boot, so logHead may appear in-range
// (0..MAX_LOG_LINES-1) by chance even though logMessages is garbage. The magic
// value is only set by clearLastLogs(), so its absence means the buffer was
// never properly initialized.
RTC_NOINIT_ATTR uint32_t rtcLogMagic;
static constexpr uint32_t LOG_RTC_MAGIC = 0xDEADBEEF;

static LogSinkFn logSink = nullptr;
static portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;

namespace {

bool s_usbTxStalled = false;

void writeUsbSerial(const char* data, const size_t len) {
  if (!data || len == 0) {
    return;
  }
  // If USB Serial/JTAG is unplugged or disabled by eFuse, avoid burning 1 ms
  // per log line; resume immediately if the TX FIFO becomes writable again.
  if (s_usbTxStalled) {
    if (!usb_serial_jtag_ll_txfifo_writable()) {
      return;
    }
    s_usbTxStalled = false;
  }
  const auto* p = reinterpret_cast<const uint8_t*>(data);
  size_t off = 0;
  // 1 ms total budget so an unplugged or eFuse-disabled USB port never stalls.
  const int64_t deadlineUs = esp_timer_get_time() + 1000;
  while (off < len) {
    if (!usb_serial_jtag_ll_txfifo_writable()) {
      if (esp_timer_get_time() >= deadlineUs) {
        s_usbTxStalled = true;
        return;
      }
      continue;
    }
    const uint32_t chunk = (len - off > 64) ? 64u : static_cast<uint32_t>(len - off);
    const int wrote = usb_serial_jtag_ll_write_txfifo(p + off, chunk);
    if (wrote <= 0) {
      if (esp_timer_get_time() >= deadlineUs) {
        s_usbTxStalled = true;
        return;
      }
      continue;
    }
    off += static_cast<size_t>(wrote);
    usb_serial_jtag_ll_txfifo_flush();
  }
}

}  // namespace

void setLogSink(LogSinkFn fn) { logSink = fn; }

static void addToLogRingBuffer(const char* message) {
  portENTER_CRITICAL(&logMux);
  if (rtcLogMagic != LOG_RTC_MAGIC || logHead >= MAX_LOG_LINES) {
    memset(logMessages, 0, sizeof(logMessages));
    logHead = 0;
    rtcLogMagic = LOG_RTC_MAGIC;
  }
  strncpy(logMessages[logHead], message, MAX_ENTRY_LEN - 1);
  logMessages[logHead][MAX_ENTRY_LEN - 1] = '\0';
  logHead = (logHead + 1) % MAX_LOG_LINES;
  portEXIT_CRITICAL(&logMux);
}

void logPrintf(const char* level, const char* origin, const char* format, ...) {
  va_list args;
  va_start(args, format);
  char buf[MAX_ENTRY_LEN];
  char* c = buf;
  {
    const unsigned long ms = static_cast<unsigned long>(esp_timer_get_time() / 1000ULL);
    int len = snprintf(c, sizeof(buf), "[%lu] [%s] [%s] ", ms, level, origin);
    if (len < 0) {
      va_end(args);
      return;
    }
    c += std::min(len, MAX_ENTRY_LEN - 1);
  }
  {
    int len = vsnprintf(c, sizeof(buf) - (c - buf), format, args);
    if (len < 0) {
      va_end(args);
      return;
    }
  }
  va_end(args);
  writeUsbSerial(buf, strnlen(buf, sizeof(buf)));
  addToLogRingBuffer(buf);
  // INF and ERR. urgent is ERR only; the sink flushes those and buffers the rest.
  if (logSink && level[0] != 'D') {
    logSink(buf, level[0] == 'E');
  }
}

std::string getLastLogs() {
  std::string output;
  output.reserve(1024);
  char line[MAX_ENTRY_LEN];
  for (size_t i = 0; i < MAX_LOG_LINES; i++) {
    size_t len = 0;
    portENTER_CRITICAL(&logMux);
    if (rtcLogMagic == LOG_RTC_MAGIC && logHead < MAX_LOG_LINES) {
      const size_t idx = (logHead + i) % MAX_LOG_LINES;
      if (logMessages[idx][0] != '\0') {
        len = strnlen(logMessages[idx], MAX_ENTRY_LEN);
        memcpy(line, logMessages[idx], len);
      }
    }
    portEXIT_CRITICAL(&logMux);
    if (len > 0) {
      output.append(line, len);
    }
  }
  return output;
}

bool sanitizeLogHead() {
  portENTER_CRITICAL(&logMux);
  const bool corrupt = rtcLogMagic != LOG_RTC_MAGIC || logHead >= MAX_LOG_LINES;
  if (corrupt) {
    logHead = 0;
  }
  portEXIT_CRITICAL(&logMux);
  return corrupt;
}

void clearLastLogs() {
  portENTER_CRITICAL(&logMux);
  for (size_t i = 0; i < MAX_LOG_LINES; i++) {
    logMessages[i][0] = '\0';
  }
  logHead = 0;
  rtcLogMagic = LOG_RTC_MAGIC;
  portEXIT_CRITICAL(&logMux);
}
