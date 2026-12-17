#pragma once

namespace HalSystem {

void begin();

// Dump panic info to SD card if necessary
void checkPanic();
bool isRebootFromPanic();

}  // namespace HalSystem
