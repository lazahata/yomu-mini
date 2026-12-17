#include "HalSystem.h"

#include <esp_attr.h>
#include <esp_system.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "HalStorage.h"
#include "Logging.h"
#include "esp_debug_helpers.h"
#include "esp_memory_utils.h"
#include "esp_private/esp_cpu_internal.h"
#include "esp_private/esp_system_attr.h"
#include "esp_private/panic_internal.h"
#ifdef __XTENSA__
#include "esp_cpu_utils.h"
#endif

#ifndef YOMU_VERSION
#define YOMU_VERSION "dev"
#endif

#define MAX_PANIC_STACK_DEPTH 32
#define PANIC_CAPTURE_MAGIC 0x50414E49u

RTC_NOINIT_ATTR char panicMessage[256];
RTC_NOINIT_ATTR HalSystem::StackFrame panicStack[MAX_PANIC_STACK_DEPTH];
#ifdef __XTENSA__
RTC_NOINIT_ATTR uint32_t panicBtPc[MAX_PANIC_STACK_DEPTH];
RTC_NOINIT_ATTR uint32_t panicBtSp[MAX_PANIC_STACK_DEPTH];
RTC_NOINIT_ATTR uint32_t panicBtCount;
RTC_NOINIT_ATTR uint32_t panicExcCause;
RTC_NOINIT_ATTR uint32_t panicExcVaddr;
#endif
// RTC_NOINIT is uninitialized on cold boot, so only this exact marker proves a
// panic diagnostic was captured before the reset.
RTC_NOINIT_ATTR volatile uint32_t panicCaptureMarker;

extern "C" {

void __real_panic_abort(const char* message);
void __real_panic_print_backtrace(const void* frame, int core);

static DRAM_ATTR const char PANIC_REASON_UNKNOWN[] = "(unknown panic reason)";
void IRAM_ATTR __wrap_panic_abort(const char* message) {
  if (!message) message = PANIC_REASON_UNKNOWN;
  // IRAM-safe bounded copy (strncpy is not IRAM-safe in panic context)
  int i = 0;
  for (; i < (int)sizeof(panicMessage) - 1 && message[i]; i++) {
    panicMessage[i] = message[i];
  }
  panicMessage[i] = '\0';
#ifdef __XTENSA__
  panicBtCount = 0;
#endif
  panicCaptureMarker = PANIC_CAPTURE_MAGIC;

  __real_panic_abort(message);
}

void IRAM_ATTR __wrap_panic_print_backtrace(const void* frame, int core) {
  if (!frame) {
    __real_panic_print_backtrace(frame, core);
    return;
  }

  if (panicCaptureMarker != PANIC_CAPTURE_MAGIC) {
    panicMessage[0] = '\0';
  }
  for (size_t i = 0; i < MAX_PANIC_STACK_DEPTH; i++) {
    panicStack[i].sp = 0;
  }

#if defined(__XTENSA__)
  const auto* xt = static_cast<const XtExcFrame*>(frame);
  panicExcCause = static_cast<uint32_t>(xt->exccause);
  panicExcVaddr = static_cast<uint32_t>(xt->excvaddr);

  esp_backtrace_frame_t bt{};
  bt.pc = static_cast<uint32_t>(xt->pc);
  bt.sp = static_cast<uint32_t>(xt->a1);
  bt.next_pc = static_cast<uint32_t>(xt->a0);
  bt.exc_frame = xt;

  uint32_t btCount = 0;
  panicBtPc[btCount] = esp_cpu_process_stack_pc(bt.pc);
  panicBtSp[btCount] = bt.sp;
  ++btCount;

  bool sane = esp_stack_ptr_is_sane(bt.sp) &&
              (esp_ptr_executable(reinterpret_cast<const void*>(esp_cpu_process_stack_pc(bt.pc))) ||
               xt->exccause == EXCCAUSE_INSTR_PROHIBITED);
  while (sane && bt.next_pc != 0 && btCount < MAX_PANIC_STACK_DEPTH) {
    if (!esp_backtrace_get_next_frame(&bt)) {
      sane = false;
    }
    panicBtPc[btCount] = esp_cpu_process_stack_pc(bt.pc);
    panicBtSp[btCount] = bt.sp;
    ++btCount;
  }
  panicBtCount = btCount;

  const uint32_t sp = static_cast<uint32_t>(xt->a1) & ~0x3u;
  constexpr uint32_t kLineBytes = 8 * sizeof(uint32_t);
  size_t depth = 0;
  for (uint32_t off = 0; off < 1024 && depth < MAX_PANIC_STACK_DEPTH; off += kLineBytes) {
    const uint32_t addr = sp + off;
    if (!esp_ptr_in_dram(reinterpret_cast<const void*>(addr)) ||
        !esp_ptr_in_dram(reinterpret_cast<const void*>(addr + kLineBytes - 1))) {
      break;
    }
    const auto* spp = reinterpret_cast<const uint32_t*>(addr);
    panicStack[depth].sp = addr;
    for (int y = 0; y < 8; ++y) {
      panicStack[depth].spp[y] = spp[y];
    }
    ++depth;
  }
  panicCaptureMarker = PANIC_CAPTURE_MAGIC;

  __real_panic_print_backtrace(frame, core);
#elif defined(__riscv)
  // Copied from components/esp_system/port/arch/riscv/panic_arch.c
  uint32_t sp = (uint32_t)((RvExcFrame*)frame)->sp;
  const int per_line = 8;
  int depth = 0;
  for (int x = 0; x < 1024; x += per_line * sizeof(uint32_t)) {
    uint32_t* spp = (uint32_t*)(sp + x);
    panicStack[depth].sp = sp + x;
    for (int y = 0; y < per_line; y++) {
      panicStack[depth].spp[y] = spp[y];
    }

    depth++;
    if (depth >= MAX_PANIC_STACK_DEPTH) {
      break;
    }
  }
  panicCaptureMarker = PANIC_CAPTURE_MAGIC;

  __real_panic_print_backtrace(frame, core);
#else
  __real_panic_print_backtrace(frame, core);
#endif
}
}

namespace HalSystem {

void begin() {
  // On a panic reboot, preserve diagnostics until checkPanic() has tried to write them to the SD card.
  // Ordinary boots clear any stale retained diagnostics.
  if (!isRebootFromPanic()) {
    clearPanic();
  } else {
    // Panic reboot: preserve logs and panic info, but clamp logHead in case the
    // panic occurred before begin() ever ran (e.g. in a static constructor).
    // If logHead was out of range, logMessages is also garbage — clear it so
    // getLastLogs() does not dump corrupt data into the crash report.
    if (sanitizeLogHead()) {
      clearLastLogs();
    }
  }
}

void checkPanic() {
  if (isRebootFromPanic()) {
    auto panicInfo = getPanicInfo(true);
    auto file = Storage.open("/crash_report.txt", O_WRITE | O_CREAT | O_TRUNC);
    if (file) {
      const size_t written = file.write(panicInfo.c_str(), panicInfo.size());
      file.close();
      if (written == panicInfo.size()) {
        // Mark consumed so a later watchdog reset is not treated as this panic.
        panicCaptureMarker = 0;
        LOG_INF("SYS", "Dumped panic info to SD card");
      } else {
        LOG_ERR("SYS", "Failed to write complete crash report (%zu of %zu bytes)", written, panicInfo.size());
      }
    } else {
      LOG_ERR("SYS", "Failed to open crash_report.txt for writing");
    }
  }
}

void clearPanic() {
  panicCaptureMarker = 0;
  panicMessage[0] = '\0';
  for (size_t i = 0; i < MAX_PANIC_STACK_DEPTH; i++) {
    panicStack[i].sp = 0;
  }
#ifdef __XTENSA__
  panicBtCount = 0;
  panicExcCause = 0;
  panicExcVaddr = 0;
#endif
  clearLastLogs();
}

std::string getPanicInfo(bool full) {
  if (!full) {
    return panicMessage;
  } else {
    std::string info;

    auto toHex = [](uint32_t value) {
      char buffer[9];
      snprintf(buffer, sizeof(buffer), "%08X", value);
      return std::string(buffer);
    };

    info += "yomu version: " YOMU_VERSION;
    info += "\n\nPanic reason: " + std::string(panicMessage);
#ifdef __XTENSA__
    if (panicCaptureMarker == PANIC_CAPTURE_MAGIC && panicBtCount > 0 && panicBtCount <= MAX_PANIC_STACK_DEPTH) {
      info += "\n\nException: cause=0x" + toHex(panicExcCause) + " vaddr=0x" + toHex(panicExcVaddr);
      info += "\nBacktrace:";
      for (uint32_t i = 0; i < panicBtCount; ++i) {
        info += " 0x" + toHex(panicBtPc[i]) + ":0x" + toHex(panicBtSp[i]);
      }
    }
#endif
    info += "\n\nLast logs:\n" + getLastLogs();
    info += "\n\nStack memory:\n";

    for (size_t i = 0; i < MAX_PANIC_STACK_DEPTH; i++) {
      if (panicStack[i].sp == 0) {
        break;
      }
      info += "0x" + toHex(panicStack[i].sp) + ": ";
      for (size_t j = 0; j < 8; j++) {
        info += "0x" + toHex(panicStack[i].spp[j]) + " ";
      }
      info += "\n";
    }

    return info;
  }
}

bool isRebootFromPanic() {
  const auto resetReason = esp_reset_reason();
  if (resetReason == ESP_RST_PANIC || resetReason == ESP_RST_CPU_LOCKUP) {
    return true;
  }

  const bool watchdogReset =
      resetReason == ESP_RST_INT_WDT || resetReason == ESP_RST_TASK_WDT || resetReason == ESP_RST_WDT;
  return watchdogReset && panicCaptureMarker == PANIC_CAPTURE_MAGIC;
}

}  // namespace HalSystem
