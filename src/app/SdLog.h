#pragma once

// INF and ERR go to /.yomu/log.txt (rolled to /.yomu/log.1.txt past 64 KB).
// DBG and high-frequency per-page timing lines stay on Serial.
// Call begin() only after Storage.begin() succeeds.
namespace sdlog {
void begin();
void flush();
void poll();
// When true, log lines stay buffered in RAM instead of opening /.yomu/log.txt
// mid-transfer and thrashing SdFat's sector cache during active SD writes.
void setDeferred(bool deferred);
}  // namespace sdlog
