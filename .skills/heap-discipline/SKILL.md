---
name: heap-discipline
description: "Memory allocation discipline for the X4 Classic (ESP32-S3, 8 MB PSRAM, one framebuffer in internal DRAM). Use whenever writing or reviewing code that allocates: new / malloc / std::vector / std::string, buffers, caches, or anything held across a loop or a screen lifecycle. Covers makeUniqueNoThrow vs raw new/malloc, fragmentation avoidance, reserve-before-push_back, alloc-once-reuse, stack vs heap sizing, ScratchHeap, and which allocations belong in PSRAM."
---

# Heap Discipline (X4 Classic)

Internal DRAM is still the scarce resource: one framebuffer, Wi-Fi, and the
32 KB deflate window live there. **Fragmentation, not total usage, is what
kills a large internal allocation.** Free-heap can read fine while the largest
free block is too small. 8 MB of octal PSRAM holds the reading face, FreeType,
the glyph cache (`fiFontMalloc` / `MALLOC_CAP_SPIRAM`), `ScratchHeap`, and
transient ingest tables (`FaceRule[]` allocated via `calloc` > 4 KB rather than
static DRAM BSS). Do not put the deflate window or the framebuffer in PSRAM.

`ScratchHeap` is the shared 1-bit picture scratch buffer reserved in PSRAM at
boot and kept reserved while reading (`TypesetBook::open`). Borrowers write
`ScratchHeap::data()` and must not free it. `WifiSession::begin()` calls
`ScratchHeap::release()` and restarts on exit to return a clean heap. Do not
malloc a second full-screen buffer; all painting is 1-bit directly into the
`Gfx` framebuffer.

## Allocation decision procedure

Ask in order; stop at the first yes.

1. **Stack?** Local, bounded, under ~256 bytes total: plain array/struct. No
   heap, no fragmentation. Keep frames lean; the main task stack is 24 KB
   because FreeType face open and EPUB inflate share it.
2. **Compile-time constant?** `static constexpr` lives in flash, costs zero DRAM.
3. **Allocated once and reused for a screen's lifetime?** Allocate in
   `onEnter`, hold in a member, release in `onExit`. Never per-frame, never
   per-iteration.
4. **Dynamic and fallible?** `makeUniqueNoThrow<T>(...)` /
   `makeUniqueNoThrow<T[]>(n)` from `lib/Memory/Memory.h`. Null-check, `LOG_ERR`
   with the size, return false. It frees on every exit path.
5. **A C/SDK API takes ownership and frees it itself?** Only then raw
   `new (std::nothrow)` / `malloc`, with a comment naming who frees it.

Bare `new` / `new[]` is never correct here: under `-fno-exceptions` it calls
`abort()` on OOM instead of returning null.

## Fragmentation rules

- `std::vector`: `reserve(n)` before any `push_back` loop. Each growth is
  alloc-copy-free (three heap ops) and leaves a hole. Unknown n: estimate high.
  A page index belongs on the SD card. Do not hold one RAM vector per page of
  a long book.
- No repeated `new`/`delete` or growing containers inside a loop or render path.
  Hoist the allocation out of the loop.
- `std::string`: acceptable on cold paths (file I/O, the
  file-transfer request, one-shot setup). Banned on hot/render paths. Build
  text with a stack `char[]` + `snprintf`; if a `std::string` is unavoidable,
  `reserve` it first.

## Justify every allocation

When you add a heap allocation, state in one line why stack/static/reuse was
rejected and the worst-case size. If you cannot name the size, you cannot
budget it, and you should not allocate it.

## Self-review before handoff

- [ ] No bare `new`/`new[]`. Every fallible alloc is `makeUniqueNoThrow`, or a
      raw alloc with an explicit owner comment.
- [ ] Every allocation is null-checked with `LOG_ERR` before the error return.
- [ ] No allocation inside a loop or render path that could be hoisted.
- [ ] Every `push_back` loop has a preceding `reserve`.
- [ ] Anything allocated in `onEnter` is released in `onExit`; member `HalFile`
      closed there too.
- [ ] No second full-screen buffer. The picture page and other large scratch
      use `ScratchHeap`.
- [ ] Each new allocation carries a one-line size + why-not-stack/static note.
