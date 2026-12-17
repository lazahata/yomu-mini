#include "ScratchHeap.h"

#include <Logging.h>
#include <esp_heap_caps.h>

#include <cstdlib>

namespace {

uint8_t* block = nullptr;
size_t capacity = 0;

constexpr size_t kGrowthBlock = 4096;

size_t roundUp(const size_t size) { return (size + (kGrowthBlock - 1)) & ~(kGrowthBlock - 1); }

size_t bytesFor(const uint16_t width, const uint16_t height) {
  // 1-bit PIC4 page bitmap: ceil(width/8) * height (48 KB for 480x800).
  const size_t rowBytes = (static_cast<size_t>(width) + 7) / 8;
  return roundUp(rowBytes * static_cast<size_t>(height));
}

void logHeap(const char* what) {
  const size_t intFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const size_t intLargest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const size_t psramFree = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  LOG_INF("HEAP", "%s: intFree=%u intLargest=%u psramFree=%u", what, static_cast<unsigned>(intFree),
          static_cast<unsigned>(intLargest), static_cast<unsigned>(psramFree));
}

}  // namespace

bool ScratchHeap::reserve(const uint16_t width, const uint16_t height) {
  const size_t need = bytesFor(width, height);
  if (block != nullptr && capacity >= need) {
    return true;
  }
  // Prefer PSRAM so the 48 KB 1-bit picture scratch buffer costs zero internal DRAM.
  uint8_t* next = static_cast<uint8_t*>(heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!next) {
    next = static_cast<uint8_t*>(malloc(need));
  }
  if (!next) {
    LOG_ERR("HEAP", "Failed to reserve scratch (%lu bytes): intFree=%u intLargest=%u psramFree=%u",
            static_cast<unsigned long>(need),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
    return false;
  }
  heap_caps_free(block);
  block = next;
  capacity = need;
  logHeap("Reserved scratch");
  return true;
}

void ScratchHeap::release() {
  heap_caps_free(block);
  block = nullptr;
  capacity = 0;
  logHeap("Released scratch");
}

uint8_t* ScratchHeap::data() { return block; }

size_t ScratchHeap::size() { return capacity; }
