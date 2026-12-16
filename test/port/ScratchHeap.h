#pragma once

#include <cstddef>
#include <cstdint>

namespace ScratchHeap {

inline uint8_t* data() {
  static uint8_t buf[256 * 1024];
  return buf;
}
inline size_t size() { return 256 * 1024; }
inline bool reserve(uint16_t, uint16_t) { return true; }
inline void release() {}

}  // namespace ScratchHeap
