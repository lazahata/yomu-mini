#pragma once

#include <Logging.h>
#include <cstdint>

inline unsigned long micros() { return millis() * 1000ul; }
inline void delay(uint32_t) {}
inline void delayMicroseconds(uint32_t) {}
inline void feedLoopWDT() {}
inline uint32_t getCpuFrequencyMhz() { return 240; }

using WdtPollHook = bool (*)();
inline WdtPollHook setWdtPollHook(WdtPollHook) { return nullptr; }
inline bool wdtPollTriggered() { return false; }
