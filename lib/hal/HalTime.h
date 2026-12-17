#pragma once

#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif
unsigned long millis(void);
unsigned long micros(void);
#ifdef __cplusplus
}
#endif

void delay(uint32_t ms);
void delayMicroseconds(uint32_t us);
void yield();
void feedLoopWDT();
uint32_t getCpuFrequencyMhz();

// Optional hook invoked by feedLoopWDT(); returning true latches wdtPollTriggered()
// so background ingest loops can stop at the next safe boundary.
using WdtPollHook = bool (*)();
WdtPollHook setWdtPollHook(WdtPollHook hook);
bool wdtPollTriggered();
