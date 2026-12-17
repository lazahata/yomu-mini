#pragma once

#include <cstddef>
#include <cstdint>

// Reusable scratch page buffer allocated in PSRAM (with DRAM fallback).
// Picture blitting and other large scratch phases borrow it instead of
// fragmenting internal DRAM.
namespace ScratchHeap {

bool reserve(uint16_t width, uint16_t height);
void release();

// Borrowed scratch buffer. Null after release. Callers may write into it and must not free it.
uint8_t* data();
size_t size();

}  // namespace ScratchHeap
