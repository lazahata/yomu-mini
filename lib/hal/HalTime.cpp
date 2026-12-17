#include "HalTime.h"

#include <esp_rom_sys.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <soc/rtc.h>

extern "C" unsigned long millis(void) {
  return static_cast<unsigned long>(esp_timer_get_time() / 1000ULL);
}

extern "C" unsigned long micros(void) {
  return static_cast<unsigned long>(esp_timer_get_time());
}

void delay(const uint32_t ms) {
  if (ms == 0) {
    taskYIELD();
    return;
  }
  const TickType_t ticks = pdMS_TO_TICKS(ms);
  vTaskDelay(ticks > 0 ? ticks : 1);
}

void delayMicroseconds(const uint32_t us) { esp_rom_delay_us(us); }

void yield() {
  feedLoopWDT();
  taskYIELD();
}

namespace {
WdtPollHook s_wdtPollHook = nullptr;
bool s_wdtPollTriggered = false;
}  // namespace

WdtPollHook setWdtPollHook(const WdtPollHook hook) {
  const WdtPollHook prev = s_wdtPollHook;
  s_wdtPollHook = hook;
  s_wdtPollTriggered = false;
  return prev;
}

bool wdtPollTriggered() { return s_wdtPollTriggered; }

void feedLoopWDT() {
  (void)esp_task_wdt_reset();
  if (s_wdtPollHook && s_wdtPollHook()) {
    s_wdtPollTriggered = true;
  }
}

uint32_t getCpuFrequencyMhz() {
  rtc_cpu_freq_config_t conf{};
  rtc_clk_cpu_freq_get_config(&conf);
  return conf.freq_mhz;
}
