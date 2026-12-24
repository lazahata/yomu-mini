#include "YtcBook.h"

#include <Gfx.h>
#include <HalTime.h>
#include <Logging.h>
#include <Memory.h>
#include <ScratchHeap.h>
#include <esp_heap_caps.h>
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_ARCHIVE_WRITING_APIS
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_DEFLATE_APIS
#define MINIZ_NO_ZLIB_APIS
#include <miniz.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>
#include <strings.h>

static_assert(sizeof(ytc::Header) == 48, "YTC header must be 48 bytes");
static_assert(sizeof(ytc::PageTableEntry) == 8, "page table entry must be 8 bytes");
static_assert(sizeof(ytc::GlyphBlockEntry) == 8, "glyph block entry must be 8 bytes");
static_assert(sizeof(ytc::GlyphHeader) == 4, "glyph header must be 4 bytes");
static_assert(sizeof(ytc::ChunkHeader) == 4, "chunk header must be 4 bytes");
static_assert(sizeof(ytc::BitmapRect) == 8, "bitmap rect must be 8 bytes");
static_assert(sizeof(ytc::ChapterHeader) == 10, "chapter header must be 10 bytes");

void YtcBook::InflateStateDeleter::operator()(void* ptr) const {
  delete static_cast<tinfl_decompressor*>(ptr);
}

bool YtcBook::hasExt(const char* path) {
  if (!path) {
    return false;
  }
  const size_t n = std::strlen(path);
  return n >= 4 && strcasecmp(path + (n - 4), ".ytc") == 0;
}

namespace {
constexpr size_t kBufferGrowthBlock = 4096;
constexpr size_t kInflateChunk = 4096;

size_t roundUpToBlock(const size_t size) {
  return (size + (kBufferGrowthBlock - 1)) & ~(kBufferGrowthBlock - 1);
}

uint16_t readU16Le(const uint8_t* p) {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

int16_t readI16Le(const uint8_t* p) { return static_cast<int16_t>(readU16Le(p)); }

bool inflateFromFile(HalFile& file, size_t remaining, uint8_t* dst, const size_t dstSize, tinfl_decompressor* decomp,
                     uint8_t* inBuf, const size_t inCap, bool& ioError, int& statusOut, size_t& decodedOut) {
  tinfl_init(decomp);
  size_t inPos = 0;
  size_t inAvail = 0;
  size_t outPos = 0;

  for (;;) {
    if (inAvail == 0 && remaining > 0) {
      inPos = 0;
      const size_t want = remaining < inCap ? remaining : inCap;
      const int got = file.read(inBuf, want);
      if (got <= 0) {
        ioError = true;
        statusOut = -100;
        decodedOut = outPos;
        return false;
      }
      inAvail = static_cast<size_t>(got);
      remaining -= inAvail;
    }

    size_t inBytes = inAvail;
    size_t outBytes = dstSize - outPos;
    const mz_uint32 flags =
        TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF | (remaining > 0 ? TINFL_FLAG_HAS_MORE_INPUT : 0u);
    const tinfl_status status =
        tinfl_decompress(decomp, inBuf + inPos, &inBytes, dst, dst + outPos, &outBytes, flags);

    inPos += inBytes;
    inAvail -= inBytes;
    outPos += outBytes;

    if (status == TINFL_STATUS_DONE) {
      statusOut = static_cast<int>(status);
      decodedOut = outPos;
      return outPos == dstSize;
    }
    if (status == TINFL_STATUS_NEEDS_MORE_INPUT) {
      if (remaining == 0 && (inAvail == 0 || (inBytes == 0 && outBytes == 0))) {
        statusOut = static_cast<int>(status);
        decodedOut = outPos;
        return false;
      }
      if (inAvail > 0 && inPos > 0) {
        memmove(inBuf, inBuf + inPos, inAvail);
        inPos = 0;
      }
      if (inAvail > 0 && remaining > 0 && inAvail < inCap) {
        const size_t space = inCap - inAvail;
        const size_t want = remaining < space ? remaining : space;
        const int got = file.read(inBuf + inAvail, want);
        if (got <= 0) {
          ioError = true;
          statusOut = -100;
          decodedOut = outPos;
          return false;
        }
        inAvail += static_cast<size_t>(got);
        remaining -= static_cast<size_t>(got);
      }
      continue;
    }
    statusOut = static_cast<int>(status);
    decodedOut = outPos;
    return false;
  }
}

void undoColumnXorDelta(uint8_t* data, const size_t width, const size_t colBytes) {
  for (size_t c = 1; c < width; ++c) {
    uint8_t* dst = data + c * colBytes;
    const uint8_t* prev = dst - colBytes;
    for (size_t k = 0; k < colBytes; ++k) {
      dst[k] ^= prev[k];
    }
  }
}

// Blits a pre-transposed 1-bit ink mask (column-major in portrait coordinates,
// 1 = black ink, 0 = transparent) into the X4 Classic 90°-CW panel framebuffer
// (phyX = y, phyY = logicalWidth - 1 - x).
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O2")))
#endif
void blitInkMaskPanelOrder(uint8_t* fb, const uint16_t stride, const int logicalWidth, const int logicalHeight,
                           const uint8_t* src, const uint16_t w, const uint16_t h, const int gx, const int gy) {
  if (!fb || !src || w == 0 || h == 0) {
    return;
  }
  if (gx >= logicalWidth || gy >= logicalHeight || gx + static_cast<int>(w) <= 0 || gy + static_cast<int>(h) <= 0) {
    return;
  }
  const size_t colBytes = (static_cast<size_t>(h) + 7) / 8;
  const uint8_t lastMask = (h & 7) ? static_cast<uint8_t>(0xFFu << (8 - (h & 7))) : 0xFFu;
  const int cStart = gx < 0 ? -gx : 0;
  const int cEnd = gx + static_cast<int>(w) > logicalWidth ? logicalWidth - gx : static_cast<int>(w);

  for (int c = cStart; c < cEnd; ++c) {
    const uint8_t* colData = src + static_cast<size_t>(c) * colBytes;
    const int phyY = logicalWidth - 1 - (gx + c);
    uint8_t* dstRow = fb + static_cast<size_t>(phyY) * stride;
    for (size_t k = 0; k < colBytes; ++k) {
      uint8_t b = colData[k];
      if (k + 1 == colBytes) {
        b &= lastMask;
      }
      if (b == 0) {
        continue;
      }
      const int y0 = gy + static_cast<int>(k) * 8;
      if (y0 >= 0 && y0 + 8 <= logicalHeight) {
        const size_t byteIdx = static_cast<size_t>(y0 >> 3);
        const uint8_t shift = static_cast<uint8_t>(y0 & 7);
        if (shift == 0) {
          dstRow[byteIdx] &= static_cast<uint8_t>(~b);
        } else {
          dstRow[byteIdx] &= static_cast<uint8_t>(~(b >> shift));
          dstRow[byteIdx + 1] &= static_cast<uint8_t>(~(b << (8 - shift)));
        }
      } else {
        for (int bit = 0; bit < 8; ++bit) {
          if (((b >> (7 - bit)) & 1u) == 0) {
            continue;
          }
          const int py = y0 + bit;
          if (py >= 0 && py < logicalHeight) {
            dstRow[py >> 3] &= static_cast<uint8_t>(~(1u << (7 - (py & 7))));
          }
        }
      }
    }
  }
}

// Blits a pre-transposed 1-bit bitmap (0 = black, 1 = white) into fb using
// X4 Classic's 90°-CW map (phyX = y, phyY = logicalWidth - 1 - x).
// Caller has already cleared fb to white when not full-frame.
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O2")))
#endif
void blitBitmapPanelOrder(uint8_t* fb, const uint16_t stride, const int logicalWidth, const int logicalHeight,
                          const uint8_t* src, const ytc::BitmapRect& rect, const int pageOx, const int pageOy) {
  const size_t colBytes = (static_cast<size_t>(rect.h) + 7) / 8;
  const int dstX = pageOx + static_cast<int>(rect.ox);
  const int dstY = pageOy + static_cast<int>(rect.oy);

  const uint8_t tailWhite = (rect.h & 7) ? static_cast<uint8_t>(0xFFu >> (rect.h & 7)) : 0x00u;
  if ((dstY & 7) == 0 && dstX >= 0 && dstY >= 0 && dstX + static_cast<int>(rect.w) <= logicalWidth &&
      dstY + static_cast<int>(rect.h) <= logicalHeight) {
    const size_t byteOff = static_cast<size_t>(dstY >> 3);
    for (uint16_t c = 0; c < rect.w; ++c) {
      const uint8_t* srcCol = src + static_cast<size_t>(c) * colBytes;
      const int phyY = logicalWidth - 1 - (dstX + static_cast<int>(c));
      uint8_t* dstCol = fb + static_cast<size_t>(phyY) * stride + byteOff;
      memcpy(dstCol, srcCol, colBytes);
      if (tailWhite != 0) {
        dstCol[colBytes - 1] |= tailWhite;
      }
    }
    return;
  }

  // Fallback for non-8-aligned vertical centering: stamp inverted ink bits.
  const uint8_t lastMask = (rect.h & 7) ? static_cast<uint8_t>(0xFFu << (8 - (rect.h & 7))) : 0xFFu;
  for (uint16_t c = 0; c < rect.w; ++c) {
    const int px = dstX + static_cast<int>(c);
    if (px < 0 || px >= logicalWidth) {
      continue;
    }
    const uint8_t* srcCol = src + static_cast<size_t>(c) * colBytes;
    const int phyY = logicalWidth - 1 - px;
    uint8_t* dstRow = fb + static_cast<size_t>(phyY) * stride;
    for (size_t k = 0; k < colBytes; ++k) {
      uint8_t ink = static_cast<uint8_t>(~srcCol[k]);
      if (k + 1 == colBytes) {
        ink &= lastMask;
      }
      if (ink == 0) {
        continue;
      }
      const int y0 = dstY + static_cast<int>(k) * 8;
      if (y0 >= 0 && y0 + 8 <= logicalHeight) {
        const size_t byteIdx = static_cast<size_t>(y0 >> 3);
        const uint8_t shift = static_cast<uint8_t>(y0 & 7);
        if (shift == 0) {
          dstRow[byteIdx] &= static_cast<uint8_t>(~ink);
        } else {
          dstRow[byteIdx] &= static_cast<uint8_t>(~(ink >> shift));
          dstRow[byteIdx + 1] &= static_cast<uint8_t>(~(ink << (8 - shift)));
        }
      } else {
        for (int bit = 0; bit < 8; ++bit) {
          if (((ink >> (7 - bit)) & 1u) == 0) {
            continue;
          }
          const int py = y0 + bit;
          if (py >= 0 && py < logicalHeight) {
            dstRow[py >> 3] &= static_cast<uint8_t>(~(1u << (7 - (py & 7))));
          }
        }
      }
    }
  }
}

// Fills a portrait rectangle directly into an X4 Classic 90°-CW panel-order
// framebuffer (phyX = y, phyY = logicalWidth - 1 - x).
void fillRectPanelOrder(uint8_t* fb, const uint16_t stride, const int logicalWidth, const int logicalHeight, int x,
                        int y, int w, int h, const bool black) {
  if (!fb || w <= 0 || h <= 0) {
    return;
  }
  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  if (x + w > logicalWidth) {
    w = logicalWidth - x;
  }
  if (y + h > logicalHeight) {
    h = logicalHeight - y;
  }
  if (w <= 0 || h <= 0) {
    return;
  }

  const int firstBit = y;
  const int lastBit = y + h - 1;
  const size_t firstByte = static_cast<size_t>(firstBit >> 3);
  const size_t lastByte = static_cast<size_t>(lastBit >> 3);
  const uint8_t firstMask = static_cast<uint8_t>(0xFFu >> (firstBit & 7));
  const uint8_t lastMask = static_cast<uint8_t>(0xFFu << (7 - (lastBit & 7)));

  uint8_t* row = fb + static_cast<size_t>(logicalWidth - x - w) * stride;
  if (firstByte == lastByte) {
    const uint8_t mask = static_cast<uint8_t>(firstMask & lastMask);
    const uint8_t clearMask = static_cast<uint8_t>(~mask);
    for (int r = 0; r < w; ++r, row += stride) {
      if (black) {
        row[firstByte] &= clearMask;
      } else {
        row[firstByte] |= mask;
      }
    }
    return;
  }

  const size_t midCount = lastByte - firstByte - 1;
  const uint8_t fillVal = black ? 0x00 : 0xFF;
  const uint8_t clearFirst = static_cast<uint8_t>(~firstMask);
  const uint8_t clearLast = static_cast<uint8_t>(~lastMask);
  for (int r = 0; r < w; ++r, row += stride) {
    if (black) {
      row[firstByte] &= clearFirst;
      if (midCount > 0) {
        memset(row + firstByte + 1, fillVal, midCount);
      }
      row[lastByte] &= clearLast;
    } else {
      row[firstByte] |= firstMask;
      if (midCount > 0) {
        memset(row + firstByte + 1, fillVal, midCount);
      }
      row[lastByte] |= lastMask;
    }
  }
}

uint16_t hashGlyphId(const uint16_t glyphId) {
  return static_cast<uint16_t>((static_cast<uint32_t>(glyphId) * 40503u) >> 7) & 0x1FFu;
}

void pushUniqueU16(uint16_t* arr, size_t& count, const size_t cap, const uint16_t val) {
  for (size_t i = 0; i < count; ++i) {
    if (arr[i] == val) {
      return;
    }
  }
  if (count < cap) {
    arr[count++] = val;
  }
}

bool containsU16(const uint16_t* arr, const size_t count, const uint16_t val) {
  for (size_t i = 0; i < count; ++i) {
    if (arr[i] == val) {
      return true;
    }
  }
  return false;
}

}  // namespace

YtcBook::~YtcBook() { close(); }

void YtcBook::resetCache() {
  pageBufferKind = PageBufferKind::Empty;
  loadedPageIndex = 0xFFFFFFFFu;
  renderedFrameWidth = 0;
  renderedFrameHeight = 0;
  renderedFrameStride = 0;
  loadedBitmapRect = {};
  glyphCacheInitialized = false;
  loadedChunkOffset = 0;
  loadedChunkRawSize = 0;
  loadedGlyphBlock = 0xFFFFFFFFu;
  loadedGlyphBlockRawSize = 0;
  cacheSlotCount = 0;
  cacheArenaUsed = 0;
  cacheClock = 0;
}

bool YtcBook::ensurePageBuffer(const size_t needed) {
  if (needed == 0) {
    return false;
  }
  if (uint8_t* shared = ScratchHeap::data(); shared != nullptr && ScratchHeap::size() >= needed) {
    if (pageBuffer != shared || pageBufferCapacity != ScratchHeap::size()) {
      pageBuffer = shared;
      pageBufferCapacity = ScratchHeap::size();
      pageBufferKind = PageBufferKind::Empty;
      loadedPageIndex = 0xFFFFFFFFu;
    }
    return true;
  }
  if (ownedPageBuf && ownedPageBufCap >= needed) {
    if (pageBuffer != ownedPageBuf.get() || pageBufferCapacity != ownedPageBufCap) {
      pageBuffer = ownedPageBuf.get();
      pageBufferCapacity = ownedPageBufCap;
      pageBufferKind = PageBufferKind::Empty;
      loadedPageIndex = 0xFFFFFFFFu;
    }
    return true;
  }
  const size_t newCap = roundUpToBlock(needed);
  // Fallback when ScratchHeap is unreserved (e.g. host tests); up to 48 KB, freed on close().
  auto next = makeUniqueNoThrow<uint8_t[]>(newCap);
  if (!next) {
    LOG_ERR("YTC", "OOM allocating page buffer (%lu B)", static_cast<unsigned long>(newCap));
    return false;
  }
  ownedPageBuf = std::move(next);
  ownedPageBufCap = newCap;
  pageBuffer = ownedPageBuf.get();
  pageBufferCapacity = ownedPageBufCap;
  pageBufferKind = PageBufferKind::Empty;
  loadedPageIndex = 0xFFFFFFFFu;
  return true;
}

bool YtcBook::ensureGlyphCacheBuffer() {
  if (glyphCacheBuffer && glyphCacheCapacity >= kGlyphCacheBytes) {
    return true;
  }
  // 52 KB dedicated LRU glyph cache (PSRAM on X4C); freed on close().
  auto next = makeUniqueNoThrow<uint8_t[]>(kGlyphCacheBytes);
  if (!next) {
    LOG_ERR("YTC", "OOM allocating glyph cache (%lu B)", static_cast<unsigned long>(kGlyphCacheBytes));
    return false;
  }
  glyphCacheBuffer = std::move(next);
  glyphCacheCapacity = kGlyphCacheBytes;
  glyphCacheInitialized = false;
  return true;
}

bool YtcBook::ensureChunkBuffer() {
  if (chunkBuffer) {
    return true;
  }
  // 8 KB decompressed glyph-stream chunk; too large for stack, reused across pages until close().
  chunkBuffer = makeUniqueNoThrow<uint8_t[]>(ytc::kMaxPageChunkRaw);
  if (!chunkBuffer) {
    LOG_ERR("YTC", "OOM allocating chunk buffer (%lu B)", static_cast<unsigned long>(ytc::kMaxPageChunkRaw));
    return false;
  }
  return true;
}

bool YtcBook::ensureGlyphBlockBuffer() {
  if (glyphBlockBuffer) {
    return true;
  }
  // 8 KB decompressed glyph-dictionary block; too large for stack, reused across pages until close().
  glyphBlockBuffer = makeUniqueNoThrow<uint8_t[]>(ytc::kMaxGlyphBlockRaw);
  if (!glyphBlockBuffer) {
    LOG_ERR("YTC", "OOM allocating glyph block buffer (%lu B)", static_cast<unsigned long>(ytc::kMaxGlyphBlockRaw));
    return false;
  }
  return true;
}

bool YtcBook::ensureInflateScratch() {
  if (!inflateBuffer) {
    // 4 KB compressed-input stream buffer; allocated lazily and reused until close().
    inflateBuffer = makeUniqueNoThrow<uint8_t[]>(kInflateChunk);
    if (!inflateBuffer) {
      LOG_ERR("YTC", "OOM allocating inflate input buffer (%lu B)", static_cast<unsigned long>(kInflateChunk));
      return false;
    }
  }
  if (!inflateState) {
    // ~11 KB tinfl_decompressor (PSRAM on X4C); owned by inflateState unique_ptr until close().
    inflateState.reset(new (std::nothrow) tinfl_decompressor());
    if (!inflateState) {
      LOG_ERR("YTC", "OOM allocating tinfl state (%lu B)", static_cast<unsigned long>(sizeof(tinfl_decompressor)));
      return false;
    }
  }
  return true;
}

void YtcBook::closeFile() {
  if (file.isOpen()) {
    file.close();
  }
}

void YtcBook::close() {
  closeFile();
  resetCache();
  pageBuffer = nullptr;
  pageBufferCapacity = 0;
  ownedPageBuf.reset();
  ownedPageBufCap = 0;
  glyphCacheBuffer.reset();
  glyphCacheCapacity = 0;
  chunkBuffer.reset();
  glyphBlockBuffer.reset();
  inflateBuffer.reset();
  inflateState.reset();
  pageTableWindowStart = 0;
  pageTableWindowCount = 0;
  glyphBlockWindowStart = 0;
  glyphBlockWindowCount = 0;
  clusterLruCount = 0;
  cachedFileSize = 0;
  opened = false;
  bookTitle[0] = '\0';
  memset(&header, 0, sizeof(header));
  chapters.clear();
  chaptersAvailable = false;
  chaptersLoaded = false;
  chaptersBroken = false;
}

bool YtcBook::ensureOpen() {
  if (file.isOpen()) {
    return true;
  }
  return Storage.openFileForRead("YTC", filepath, file);
}

uint32_t YtcBook::clusterLruLookup(const uint32_t offset) {
  for (uint8_t i = 0; i < clusterLruCount; ++i) {
    if (clusterLru[i].offset != offset) {
      continue;
    }
    const uint32_t cluster = clusterLru[i].cluster;
    if (i != 0) {
      const ClusterLruSlot hit = clusterLru[i];
      memmove(&clusterLru[1], &clusterLru[0], static_cast<size_t>(i) * sizeof(ClusterLruSlot));
      clusterLru[0] = hit;
    }
    return cluster;
  }
  return 0;
}

void YtcBook::clusterLruRemember(const uint32_t offset, const uint32_t cluster) {
  if (cluster == 0) {
    return;
  }
  uint8_t found = clusterLruCount;
  for (uint8_t i = 0; i < clusterLruCount; ++i) {
    if (clusterLru[i].offset == offset) {
      found = i;
      break;
    }
  }
  if (found == 0 && clusterLruCount > 0 && clusterLru[0].offset == offset) {
    clusterLru[0].cluster = cluster;
    return;
  }
  const ClusterLruSlot slot{offset, cluster};
  if (found < clusterLruCount) {
    memmove(&clusterLru[1], &clusterLru[0], static_cast<size_t>(found) * sizeof(ClusterLruSlot));
    clusterLru[0] = slot;
    return;
  }
  const uint8_t shift = clusterLruCount < kClusterLruSize ? clusterLruCount : static_cast<uint8_t>(kClusterLruSize - 1);
  if (shift > 0) {
    memmove(&clusterLru[1], &clusterLru[0], static_cast<size_t>(shift) * sizeof(ClusterLruSlot));
  }
  clusterLru[0] = slot;
  if (clusterLruCount < kClusterLruSize) {
    ++clusterLruCount;
  }
}

bool YtcBook::seekCached(const uint32_t offset, bool& clusterHit) {
  const uint32_t cachedCluster = clusterLruLookup(offset);
  if (cachedCluster != 0) {
    file.setPos(offset, cachedCluster);
    clusterHit = true;
    return true;
  }
  clusterHit = false;
  if (!file.seek64(offset)) {
    return false;
  }
  uint64_t pos = 0;
  uint32_t cluster = 0;
  if (file.getPos(&pos, &cluster)) {
    clusterLruRemember(offset, cluster);
  }
  return true;
}

ytc::Error YtcBook::open(const char* path) {
  close();
  if (!path || path[0] == '\0') {
    LOG_ERR("YTC", "Empty path");
    error = ytc::Error::FileNotFound;
    return error;
  }
  snprintf(filepath, sizeof(filepath), "%s", path);

  if (!Storage.openFileForRead("YTC", filepath, file)) {
    LOG_ERR("YTC", "Not found %s", filepath);
    error = ytc::Error::FileNotFound;
    return error;
  }

  cachedFileSize = file.fileSize64();
  error = readHeader();
  if (error != ytc::Error::Ok) {
    closeFile();
    return error;
  }

  error = readTitle();
  if (error != ytc::Error::Ok) {
    closeFile();
    return error;
  }

  if (bookTitle[0] == '\0') {
    const char* slash = strrchr(filepath, '/');
    const char* name = slash ? slash + 1 : filepath;
    snprintf(bookTitle, sizeof(bookTitle), "%s", name);
  }

  chaptersAvailable = header.chapterCount > 0 && header.chapterOffset >= sizeof(ytc::Header);

  if (file.probeContiguous()) {
    LOG_DBG("YTC", "File is contiguous");
  } else {
    LOG_DBG("YTC", "File is not contiguous");
  }

  resetCache();
  opened = true;
  LOG_INF("YTC", "Opened %s (%lu pages, %ux%u, %u glyphs, title='%s') intFree=%u intLargest=%u", filepath,
          static_cast<unsigned long>(header.pageCount), header.width, header.height, header.glyphCount, bookTitle,
          static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
  return ytc::Error::Ok;
}

ytc::Error YtcBook::readHeader() {
  uint8_t raw[sizeof(ytc::Header)];
  const int n = file.read(raw, sizeof(raw));
  if (n != static_cast<int>(sizeof(raw))) {
    LOG_ERR("YTC", "Short header read (%d of %u)", n, static_cast<unsigned>(sizeof(raw)));
    return ytc::Error::ReadError;
  }
  memcpy(&header, raw, sizeof(header));

  if (header.magic != ytc::YTC_MAGIC) {
    LOG_ERR("YTC", "Bad magic 0x%08lX (need YTC)", static_cast<unsigned long>(header.magic));
    return ytc::Error::InvalidMagic;
  }
  if (header.versionMajor != ytc::YTC_VERSION_MAJOR || header.versionMinor != ytc::YTC_VERSION_MINOR) {
    LOG_ERR("YTC", "Unsupported version %u.%u", header.versionMajor, header.versionMinor);
    return ytc::Error::InvalidVersion;
  }
  if (header.width == 0 || header.height == 0 || header.pageCount == 0 || header.pageCount > ytc::kMaxPages) {
    LOG_ERR("YTC", "Invalid geometry/pages (%ux%u, %lu)", header.width, header.height,
            static_cast<unsigned long>(header.pageCount));
    return ytc::Error::CorruptedHeader;
  }

  const uint64_t pageTableBytes = static_cast<uint64_t>(header.pageCount) * sizeof(ytc::PageTableEntry);
  if (header.pageTableOffset < sizeof(ytc::Header) || header.pageTableOffset > cachedFileSize ||
      cachedFileSize - header.pageTableOffset < pageTableBytes) {
    LOG_ERR("YTC", "Page table out of bounds (off=%lu count=%lu file=%llu)",
            static_cast<unsigned long>(header.pageTableOffset), static_cast<unsigned long>(header.pageCount),
            static_cast<unsigned long long>(cachedFileSize));
    return ytc::Error::CorruptedHeader;
  }

  if (header.glyphCount > 0) {
    if (header.glyphBlockSize == 0 || header.glyphBlockSize > ytc::kMaxGlyphBlockSize) {
      LOG_ERR("YTC", "Invalid glyphBlockSize %u", header.glyphBlockSize);
      return ytc::Error::CorruptedHeader;
    }
    const uint32_t expectedBlocks =
        (static_cast<uint32_t>(header.glyphCount) + header.glyphBlockSize - 1u) / header.glyphBlockSize;
    if (header.glyphBlockCount != expectedBlocks) {
      LOG_ERR("YTC", "Glyph block count mismatch (%u vs %lu)", header.glyphBlockCount,
              static_cast<unsigned long>(expectedBlocks));
      return ytc::Error::CorruptedHeader;
    }
    const uint64_t blockTableBytes = static_cast<uint64_t>(header.glyphBlockCount) * sizeof(ytc::GlyphBlockEntry);
    if (header.glyphBlockTableOffset < sizeof(ytc::Header) || header.glyphBlockTableOffset > cachedFileSize ||
        cachedFileSize - header.glyphBlockTableOffset < blockTableBytes) {
      LOG_ERR("YTC", "Glyph block table out of bounds");
      return ytc::Error::CorruptedHeader;
    }
  }

  if (header.chapterCount > 0 &&
      (header.chapterOffset < sizeof(ytc::Header) || header.chapterOffset >= cachedFileSize)) {
    LOG_ERR("YTC", "Chapter table offset out of bounds");
    return ytc::Error::CorruptedHeader;
  }

  return ytc::Error::Ok;
}

ytc::Error YtcBook::readTitle() {
  bookTitle[0] = '\0';
  if (header.titleLen == 0) {
    return ytc::Error::Ok;
  }
  if (sizeof(ytc::Header) + static_cast<uint64_t>(header.titleLen) > cachedFileSize) {
    return ytc::Error::CorruptedHeader;
  }
  const size_t toRead = header.titleLen < sizeof(bookTitle) - 1 ? header.titleLen : sizeof(bookTitle) - 1;
  // File position is already right after Header.
  const int got = file.read(bookTitle, toRead);
  if (got != static_cast<int>(toRead)) {
    LOG_ERR("YTC", "Short title read");
    return ytc::Error::ReadError;
  }
  bookTitle[toRead] = '\0';
  return ytc::Error::Ok;
}

bool YtcBook::ensurePageTableWindow(const uint32_t pageIndex) {
  if (pageTableWindowCount > 0 && pageIndex >= pageTableWindowStart &&
      pageIndex < pageTableWindowStart + pageTableWindowCount) {
    return true;
  }
  if (header.pageCount == 0 || !ensureOpen()) {
    return false;
  }

  uint32_t start = pageIndex >= kPageTableLookbehind ? pageIndex - kPageTableLookbehind : 0;
  if (start + kPageTableWindowSize > header.pageCount) {
    start = header.pageCount > kPageTableWindowSize ? header.pageCount - kPageTableWindowSize : 0;
  }
  const uint32_t remaining = header.pageCount - start;
  const uint16_t count =
      remaining < kPageTableWindowSize ? static_cast<uint16_t>(remaining) : kPageTableWindowSize;
  if (count == 0) {
    return false;
  }

  const uint64_t offset =
      static_cast<uint64_t>(header.pageTableOffset) + static_cast<uint64_t>(start) * sizeof(ytc::PageTableEntry);
  const size_t bytes = static_cast<size_t>(count) * sizeof(ytc::PageTableEntry);
  if (!file.seek64(offset) || file.read(reinterpret_cast<uint8_t*>(pageTableWindow), bytes) != static_cast<int>(bytes)) {
    pageTableWindowCount = 0;
    LOG_ERR("YTC", "Page table window read failed (start=%lu count=%u)", static_cast<unsigned long>(start), count);
    return false;
  }
  pageTableWindowStart = start;
  pageTableWindowCount = count;
  return true;
}

ytc::Error YtcBook::readPageTableEntry(const uint32_t pageIndex, ytc::PageInfo& info) {
  if (pageIndex >= header.pageCount) {
    return ytc::Error::PageOutOfRange;
  }
  ytc::PageTableEntry entry{};
  if (ensurePageTableWindow(pageIndex)) {
    entry = pageTableWindow[pageIndex - pageTableWindowStart];
  } else {
    if (!ensureOpen()) {
      return ytc::Error::FileNotFound;
    }
    const uint64_t off =
        static_cast<uint64_t>(header.pageTableOffset) + static_cast<uint64_t>(pageIndex) * sizeof(ytc::PageTableEntry);
    if (!file.seek64(off) ||
        file.read(reinterpret_cast<uint8_t*>(&entry), sizeof(entry)) != static_cast<int>(sizeof(entry))) {
      return ytc::Error::ReadError;
    }
  }

  const uint8_t rawType = static_cast<uint8_t>(entry.meta >> 28);
  if (rawType > static_cast<uint8_t>(ytc::PageType::BitmapDelta)) {
    LOG_ERR("YTC", "Page %lu has unknown type %u", static_cast<unsigned long>(pageIndex), rawType);
    return ytc::Error::CorruptedHeader;
  }
  info.type = static_cast<ytc::PageType>(rawType);
  info.offset = entry.offset;
  if (info.type == ytc::PageType::GlyphChunk) {
    info.subIndex = static_cast<uint8_t>((entry.meta >> 20) & 0xFFu);
    info.size = entry.meta & 0xFFFFFu;
  } else {
    info.subIndex = 0;
    info.size = entry.meta & 0x0FFFFFFFu;
  }
  if (info.offset < sizeof(ytc::Header) || static_cast<uint64_t>(info.offset) + info.size > cachedFileSize) {
    LOG_ERR("YTC", "Page %lu payload out of bounds (off=%lu size=%lu)", static_cast<unsigned long>(pageIndex),
            static_cast<unsigned long>(info.offset), static_cast<unsigned long>(info.size));
    return ytc::Error::CorruptedHeader;
  }
  return ytc::Error::Ok;
}

bool YtcBook::ensureGlyphBlockWindow(const uint16_t blockIndex) {
  if (glyphBlockWindowCount > 0 && blockIndex >= glyphBlockWindowStart &&
      blockIndex < glyphBlockWindowStart + glyphBlockWindowCount) {
    return true;
  }
  if (header.glyphBlockCount == 0 || !ensureOpen()) {
    return false;
  }
  uint32_t start = blockIndex >= kGlyphBlockLookbehind ? blockIndex - kGlyphBlockLookbehind : 0;
  if (start + kGlyphBlockWindowSize > header.glyphBlockCount) {
    start = header.glyphBlockCount > kGlyphBlockWindowSize ? header.glyphBlockCount - kGlyphBlockWindowSize : 0;
  }
  const uint32_t remaining = header.glyphBlockCount - start;
  const uint16_t count =
      remaining < kGlyphBlockWindowSize ? static_cast<uint16_t>(remaining) : kGlyphBlockWindowSize;
  const uint64_t off =
      static_cast<uint64_t>(header.glyphBlockTableOffset) + static_cast<uint64_t>(start) * sizeof(ytc::GlyphBlockEntry);
  const size_t bytes = static_cast<size_t>(count) * sizeof(ytc::GlyphBlockEntry);
  if (!file.seek64(off) ||
      file.read(reinterpret_cast<uint8_t*>(glyphBlockWindow), bytes) != static_cast<int>(bytes)) {
    glyphBlockWindowCount = 0;
    return false;
  }
  glyphBlockWindowStart = start;
  glyphBlockWindowCount = count;
  return true;
}

ytc::Error YtcBook::readGlyphBlockEntry(const uint16_t blockIndex, ytc::GlyphBlockEntry& entry) {
  if (blockIndex >= header.glyphBlockCount) {
    return ytc::Error::CorruptedHeader;
  }
  if (ensureGlyphBlockWindow(blockIndex)) {
    entry = glyphBlockWindow[blockIndex - glyphBlockWindowStart];
  } else {
    if (!ensureOpen()) {
      return ytc::Error::FileNotFound;
    }
    const uint64_t off = static_cast<uint64_t>(header.glyphBlockTableOffset) +
                         static_cast<uint64_t>(blockIndex) * sizeof(ytc::GlyphBlockEntry);
    if (!file.seek64(off) ||
        file.read(reinterpret_cast<uint8_t*>(&entry), sizeof(entry)) != static_cast<int>(sizeof(entry))) {
      return ytc::Error::ReadError;
    }
  }
  const uint16_t rawSize = entry.rawSizeAndFlags & ytc::kGlyphBlockSizeMask;
  if (rawSize == 0 || rawSize > ytc::kMaxGlyphBlockRaw || entry.offset < sizeof(ytc::Header) ||
      static_cast<uint64_t>(entry.offset) + entry.diskSize > cachedFileSize) {
    LOG_ERR("YTC", "Glyph block %u invalid (off=%lu disk=%u raw=%u)", blockIndex,
            static_cast<unsigned long>(entry.offset), entry.diskSize, rawSize);
    return ytc::Error::CorruptedHeader;
  }
  return ytc::Error::Ok;
}

// -----------------------------------------------------------------------------
// LRU glyph cache laid out inside glyphCacheBuffer:
//   [0 .. 1023]:      uint16_t hashTable[512]
//   [1024 .. 5631]:   GlyphCacheSlot slots[384]
//   [5632 .. cap-1]:  packed glyph ink-mask byte arena
// -----------------------------------------------------------------------------

uint16_t* YtcBook::cacheHashTable() const { return reinterpret_cast<uint16_t*>(glyphCacheBuffer.get()); }

YtcBook::GlyphCacheSlot* YtcBook::cacheSlots() const {
  return reinterpret_cast<GlyphCacheSlot*>(glyphCacheBuffer.get() + kCacheHashSize * sizeof(uint16_t));
}

uint8_t* YtcBook::cacheArena() const {
  return glyphCacheBuffer.get() + kCacheHashSize * sizeof(uint16_t) + kMaxCacheSlots * sizeof(GlyphCacheSlot);
}

size_t YtcBook::cacheArenaCapacity() const {
  constexpr size_t kMetaBytes = kCacheHashSize * sizeof(uint16_t) + kMaxCacheSlots * sizeof(GlyphCacheSlot);
  if (glyphCacheCapacity <= kMetaBytes) {
    return 0;
  }
  const size_t avail = glyphCacheCapacity - kMetaBytes;
  return avail > 0xFFFFu ? 0xFFFFu : avail;
}

void YtcBook::initGlyphCache() {
  glyphCacheInitialized = true;
  cacheSlotCount = 0;
  cacheArenaUsed = 0;
  cacheClock = 1;
  uint16_t* ht = cacheHashTable();
  for (uint16_t i = 0; i < kCacheHashSize; ++i) {
    ht[i] = kEmptySlot;
  }
}

void YtcBook::rebuildCacheHash() {
  uint16_t* ht = cacheHashTable();
  for (uint16_t i = 0; i < kCacheHashSize; ++i) {
    ht[i] = kEmptySlot;
  }
  GlyphCacheSlot* slots = cacheSlots();
  for (uint16_t i = 0; i < cacheSlotCount; ++i) {
    uint16_t bucket = hashGlyphId(slots[i].glyphId);
    while (ht[bucket] != kEmptySlot) {
      bucket = static_cast<uint16_t>((bucket + 1u) & (kCacheHashSize - 1u));
    }
    ht[bucket] = i;
  }
}

YtcBook::GlyphCacheSlot* YtcBook::findCachedGlyph(const uint16_t glyphId) {
  if (!glyphCacheInitialized || !glyphCacheBuffer || cacheSlotCount == 0) {
    return nullptr;
  }
  const uint16_t* ht = cacheHashTable();
  GlyphCacheSlot* slots = cacheSlots();
  uint16_t bucket = hashGlyphId(glyphId);
  for (uint16_t probes = 0; probes < kCacheHashSize; ++probes) {
    const uint16_t idx = ht[bucket];
    if (idx == kEmptySlot) {
      return nullptr;
    }
    if (slots[idx].glyphId == glyphId) {
      return &slots[idx];
    }
    bucket = static_cast<uint16_t>((bucket + 1u) & (kCacheHashSize - 1u));
  }
  return nullptr;
}

bool YtcBook::compactGlyphCache(const uint32_t pinnedMinStamp, const size_t neededBytes) {
  const size_t cap = cacheArenaCapacity();
  if (neededBytes > cap) {
    return false;
  }
  GlyphCacheSlot* slots = cacheSlots();

  // Check first (without mutating slots) whether evicting unpinned entries can satisfy the request.
  uint16_t pinnedCount = 0;
  size_t pinnedBytes = 0;
  size_t totalBytes = 0;
  for (uint16_t i = 0; i < cacheSlotCount; ++i) {
    const size_t len = static_cast<size_t>(slots[i].width) * ((static_cast<size_t>(slots[i].height) + 7u) / 8u);
    totalBytes += len;
    if (slots[i].stamp >= pinnedMinStamp) {
      ++pinnedCount;
      pinnedBytes += len;
    }
  }
  if (pinnedCount >= kMaxCacheSlots || pinnedBytes + neededBytes > cap) {
    return false;
  }

  // Sort in place oldest-first; all evictable entries (stamp < pinnedMinStamp) form a prefix.
  std::sort(slots, slots + cacheSlotCount,
            [](const GlyphCacheSlot& a, const GlyphCacheSlot& b) { return a.stamp < b.stamp; });

  // Target freeing at least neededBytes and ~35% of arena capacity to amortize compaction.
  const size_t targetUsed = cap > neededBytes ? std::min(cap - neededBytes, (cap * 65u) / 100u) : 0;
  const uint16_t targetSlots = static_cast<uint16_t>((kMaxCacheSlots * 75u) / 100u);

  uint16_t dropCount = 0;
  uint16_t remainingSlots = cacheSlotCount;
  size_t remainingBytes = totalBytes;
  while (dropCount < cacheSlotCount && slots[dropCount].stamp < pinnedMinStamp) {
    if (remainingSlots < kMaxCacheSlots && remainingSlots <= targetSlots && remainingBytes <= targetUsed) {
      break;
    }
    const size_t len =
        static_cast<size_t>(slots[dropCount].width) * ((static_cast<size_t>(slots[dropCount].height) + 7u) / 8u);
    remainingBytes -= len;
    --remainingSlots;
    ++dropCount;
  }

  const uint16_t keepCount = static_cast<uint16_t>(cacheSlotCount - dropCount);
  if (dropCount > 0 && keepCount > 0) {
    memmove(slots, slots + dropCount, static_cast<size_t>(keepCount) * sizeof(GlyphCacheSlot));
  }

  // Sort survivors by dataOffset ascending so in-place memmove never overwrites live bytes.
  std::sort(slots, slots + keepCount,
            [](const GlyphCacheSlot& a, const GlyphCacheSlot& b) { return a.dataOffset < b.dataOffset; });

  uint8_t* arena = cacheArena();
  uint32_t writeOff = 0;
  for (uint16_t i = 0; i < keepCount; ++i) {
    const size_t len = static_cast<size_t>(slots[i].width) * ((static_cast<size_t>(slots[i].height) + 7u) / 8u);
    if (len > 0 && slots[i].dataOffset != writeOff) {
      memmove(arena + writeOff, arena + slots[i].dataOffset, len);
    }
    slots[i].dataOffset = static_cast<uint16_t>(writeOff);
    writeOff += static_cast<uint32_t>(len);
  }
  cacheSlotCount = keepCount;
  cacheArenaUsed = writeOff;
  rebuildCacheHash();
  return true;
}

bool YtcBook::insertCachedGlyph(const uint16_t glyphId, const ytc::GlyphHeader& gh, const uint8_t* data,
                                const size_t len, const uint32_t stamp, const uint32_t pinnedMinStamp) {
  if (GlyphCacheSlot* existing = findCachedGlyph(glyphId)) {
    if (stamp > existing->stamp) {
      existing->stamp = stamp;
    }
    return true;
  }
  const size_t cap = cacheArenaCapacity();
  if (len > cap) {
    return false;
  }
  if (cacheSlotCount >= kMaxCacheSlots || cacheArenaUsed + len > cap) {
    if (!compactGlyphCache(pinnedMinStamp, len)) {
      return false;
    }
  }

  uint8_t* arena = cacheArena();
  if (len > 0) {
    memcpy(arena + cacheArenaUsed, data, len);
  }
  const uint16_t idx = cacheSlotCount++;
  GlyphCacheSlot& slot = cacheSlots()[idx];
  slot.stamp = stamp;
  slot.glyphId = glyphId;
  slot.dataOffset = static_cast<uint16_t>(cacheArenaUsed);
  slot.width = gh.width;
  slot.height = gh.height;
  slot.xOffset = gh.xOffset;
  slot.yOffset = gh.yOffset;
  cacheArenaUsed += static_cast<uint32_t>(len);

  uint16_t* ht = cacheHashTable();
  uint16_t bucket = hashGlyphId(glyphId);
  while (ht[bucket] != kEmptySlot) {
    bucket = static_cast<uint16_t>((bucket + 1u) & (kCacheHashSize - 1u));
  }
  ht[bucket] = idx;
  return true;
}

// -----------------------------------------------------------------------------
// Page chunks & glyph blocks
// -----------------------------------------------------------------------------

ytc::Error YtcBook::ensurePageChunkLoaded(const ytc::PageInfo& page, const uint8_t*& streamOut, size_t& streamLenOut) {
  if (!ensureChunkBuffer()) {
    return ytc::Error::OutOfMemory;
  }

  if (loadedChunkOffset != page.offset || loadedChunkRawSize == 0) {
    if (page.size < sizeof(ytc::ChunkHeader)) {
      return ytc::Error::CorruptedHeader;
    }
    bool clusterHit = false;
    if (!seekCached(page.offset, clusterHit)) {
      return ytc::Error::ReadError;
    }
    ytc::ChunkHeader ch{};
    if (file.read(&ch, sizeof(ch)) != static_cast<int>(sizeof(ch))) {
      return ytc::Error::ReadError;
    }
    if (ch.rawSize < 2 || ch.rawSize > ytc::kMaxPageChunkRaw) {
      LOG_ERR("YTC", "Bad chunk rawSize %u at %lu", ch.rawSize, static_cast<unsigned long>(page.offset));
      return ytc::Error::CorruptedHeader;
    }
    const size_t bodyDisk = page.size - sizeof(ytc::ChunkHeader);
    if ((ch.flags & ytc::kChunkFlagDeflate) == 0) {
      if (bodyDisk != ch.rawSize) {
        return ytc::Error::CorruptedHeader;
      }
      if (file.read(chunkBuffer.get(), ch.rawSize) != static_cast<int>(ch.rawSize)) {
        return ytc::Error::ReadError;
      }
    } else {
      if (!ensureInflateScratch()) {
        return ytc::Error::OutOfMemory;
      }
      bool ioError = false;
      int tinflStatus = 0;
      size_t decodedLen = 0;
      if (!inflateFromFile(file, bodyDisk, chunkBuffer.get(), ch.rawSize,
                           static_cast<tinfl_decompressor*>(inflateState.get()), inflateBuffer.get(), kInflateChunk,
                           ioError, tinflStatus, decodedLen)) {
        LOG_ERR("YTC", "Chunk inflate failed off=%lu status=%d decoded=%u expected=%u",
                static_cast<unsigned long>(page.offset), tinflStatus, static_cast<unsigned>(decodedLen), ch.rawSize);
        loadedChunkOffset = 0;
        loadedChunkRawSize = 0;
        return ioError ? ytc::Error::ReadError : ytc::Error::DecodeFailed;
      }
    }
    loadedChunkOffset = page.offset;
    loadedChunkRawSize = ch.rawSize;
  }

  // Parse chunk index: u16 count + u16 lengths[count] + concatenated streams.
  const uint8_t* chunk = chunkBuffer.get();
  const uint16_t count = readU16Le(chunk);
  const size_t tableBytes = 2u + static_cast<size_t>(count) * 2u;
  if (count == 0 || page.subIndex >= count || tableBytes > loadedChunkRawSize) {
    return ytc::Error::CorruptedHeader;
  }
  size_t pos = tableBytes;
  for (uint16_t i = 0; i < count; ++i) {
    const uint16_t len = readU16Le(chunk + 2u + static_cast<size_t>(i) * 2u);
    if (pos + len > loadedChunkRawSize) {
      return ytc::Error::CorruptedHeader;
    }
    if (i == page.subIndex) {
      streamOut = chunk + pos;
      streamLenOut = len;
      return ytc::Error::Ok;
    }
    pos += len;
  }
  return ytc::Error::CorruptedHeader;
}

ytc::Error YtcBook::loadGlyphBlock(const uint16_t blockIndex) {
  if (loadedGlyphBlock == blockIndex && loadedGlyphBlockRawSize > 0) {
    return ytc::Error::Ok;
  }
  if (!ensureGlyphBlockBuffer()) {
    return ytc::Error::OutOfMemory;
  }

  ytc::GlyphBlockEntry entry{};
  const ytc::Error entryErr = readGlyphBlockEntry(blockIndex, entry);
  if (entryErr != ytc::Error::Ok) {
    return entryErr;
  }

  const uint16_t rawSize = entry.rawSizeAndFlags & ytc::kGlyphBlockSizeMask;
  const bool isRaw = (entry.rawSizeAndFlags & ytc::kGlyphBlockFlagRaw) != 0;
  const bool isDelta = (entry.rawSizeAndFlags & ytc::kGlyphBlockFlagDelta) != 0;

  bool clusterHit = false;
  if (!seekCached(entry.offset, clusterHit)) {
    return ytc::Error::ReadError;
  }

  uint8_t* blockBuf = glyphBlockBuffer.get();
  if (isRaw) {
    if (entry.diskSize != rawSize) {
      return ytc::Error::CorruptedHeader;
    }
    if (file.read(blockBuf, rawSize) != static_cast<int>(rawSize)) {
      return ytc::Error::ReadError;
    }
  } else {
    if (!ensureInflateScratch()) {
      return ytc::Error::OutOfMemory;
    }
    bool ioError = false;
    int tinflStatus = 0;
    size_t decodedLen = 0;
    if (!inflateFromFile(file, entry.diskSize, blockBuf, rawSize,
                         static_cast<tinfl_decompressor*>(inflateState.get()), inflateBuffer.get(), kInflateChunk,
                         ioError, tinflStatus, decodedLen)) {
      LOG_ERR("YTC", "Glyph block %u inflate failed status=%d decoded=%u expected=%u", blockIndex, tinflStatus,
              static_cast<unsigned>(decodedLen), rawSize);
      loadedGlyphBlock = 0xFFFFFFFFu;
      loadedGlyphBlockRawSize = 0;
      return ioError ? ytc::Error::ReadError : ytc::Error::DecodeFailed;
    }
  }

  // Validate block structure and undo per-glyph column-XOR delta in place.
  const uint32_t firstId = static_cast<uint32_t>(blockIndex) * header.glyphBlockSize;
  const uint32_t count =
      std::min<uint32_t>(header.glyphBlockSize, static_cast<uint32_t>(header.glyphCount) - firstId);
  size_t pos = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (pos + sizeof(ytc::GlyphHeader) > rawSize) {
      loadedGlyphBlock = 0xFFFFFFFFu;
      loadedGlyphBlockRawSize = 0;
      return ytc::Error::CorruptedHeader;
    }
    ytc::GlyphHeader gh{};
    memcpy(&gh, blockBuf + pos, sizeof(gh));
    pos += sizeof(gh);
    const size_t colBytes = (static_cast<size_t>(gh.height) + 7u) / 8u;
    const size_t dataLen = static_cast<size_t>(gh.width) * colBytes;
    if (pos + dataLen > rawSize) {
      loadedGlyphBlock = 0xFFFFFFFFu;
      loadedGlyphBlockRawSize = 0;
      return ytc::Error::CorruptedHeader;
    }
    if (isDelta && gh.width > 1 && colBytes > 0) {
      undoColumnXorDelta(blockBuf + pos, gh.width, colBytes);
    }
    pos += dataLen;
  }

  loadedGlyphBlock = blockIndex;
  loadedGlyphBlockRawSize = rawSize;
  return ytc::Error::Ok;
}

ytc::Error YtcBook::cacheGlyphBlock(const uint16_t blockIndex, const uint16_t* neededGlyphs, const size_t neededCount,
                                    const uint32_t pinnedStamp) {
  const ytc::Error err = loadGlyphBlock(blockIndex);
  if (err != ytc::Error::Ok) {
    return err;
  }

  const uint8_t* blockBuf = glyphBlockBuffer.get();
  const uint32_t firstId = static_cast<uint32_t>(blockIndex) * header.glyphBlockSize;
  const uint32_t count =
      std::min<uint32_t>(header.glyphBlockSize, static_cast<uint32_t>(header.glyphCount) - firstId);

  // Pass A: insert glyphs explicitly needed by the current page (pinned).
  size_t pos = 0;
  for (uint32_t i = 0; i < count; ++i) {
    ytc::GlyphHeader gh{};
    memcpy(&gh, blockBuf + pos, sizeof(gh));
    pos += sizeof(gh);
    const size_t dataLen = static_cast<size_t>(gh.width) * ((static_cast<size_t>(gh.height) + 7u) / 8u);
    const uint16_t gid = static_cast<uint16_t>(firstId + i);
    if (containsU16(neededGlyphs, neededCount, gid)) {
      insertCachedGlyph(gid, gh, blockBuf + pos, dataLen, pinnedStamp, pinnedStamp);
    }
    pos += dataLen;
  }

  // Pass B: opportunistically cache sibling glyphs from the same block if room
  // remains without evicting current-page glyphs (helps sequential reading).
  const uint32_t opportunStamp = pinnedStamp > 1 ? pinnedStamp - 1u : 0u;
  pos = 0;
  for (uint32_t i = 0; i < count; ++i) {
    ytc::GlyphHeader gh{};
    memcpy(&gh, blockBuf + pos, sizeof(gh));
    pos += sizeof(gh);
    const size_t dataLen = static_cast<size_t>(gh.width) * ((static_cast<size_t>(gh.height) + 7u) / 8u);
    const uint16_t gid = static_cast<uint16_t>(firstId + i);
    if (!containsU16(neededGlyphs, neededCount, gid) && findCachedGlyph(gid) == nullptr) {
      if (cacheSlotCount < kMaxCacheSlots && cacheArenaUsed + dataLen <= cacheArenaCapacity()) {
        insertCachedGlyph(gid, gh, blockBuf + pos, dataLen, opportunStamp, pinnedStamp);
      }
    }
    pos += dataLen;
  }
  return ytc::Error::Ok;
}

ytc::Error YtcBook::warmGlyphPage(const ytc::PageInfo& page, const uint8_t*& streamOut, size_t& streamLenOut,
                                  bool& hadCacheMiss) {
  hadCacheMiss = false;
  if (!ensureGlyphCacheBuffer()) {
    return ytc::Error::OutOfMemory;
  }
  if (!glyphCacheInitialized) {
    initGlyphCache();
  }

  const ytc::Error chunkErr = ensurePageChunkLoaded(page, streamOut, streamLenOut);
  if (chunkErr != ytc::Error::Ok) {
    return chunkErr;
  }

  const uint32_t pageStamp = ++cacheClock;
  size_t neededCount = 0;
  size_t missingBlockCount = 0;

  auto recordGlyph = [&](const uint16_t gid) -> bool {
    if (gid >= header.glyphCount) {
      return false;
    }
    if (GlyphCacheSlot* slot = findCachedGlyph(gid)) {
      slot->stamp = pageStamp;
      return true;
    }
    hadCacheMiss = true;
    pushUniqueU16(pageNeededGlyphs, neededCount, kMaxPageNeededGlyphs, gid);
    const uint16_t blockIdx = static_cast<uint16_t>(gid / header.glyphBlockSize);
    pushUniqueU16(pageMissingBlocks, missingBlockCount, kMaxPageMissingBlocks, blockIdx);
    return true;
  };

  size_t pos = 0;
  while (pos < streamLenOut) {
    const uint8_t op = streamOut[pos++];
    if ((op & 0x80u) == 0) {
      if (!recordGlyph(op)) {
        return ytc::Error::CorruptedHeader;
      }
    } else if ((op & 0xC0u) == 0x80u) {
      if (pos >= streamLenOut) {
        return ytc::Error::CorruptedHeader;
      }
      const uint16_t gid = static_cast<uint16_t>((op & 0x3Fu) << 8) | streamOut[pos++];
      if (!recordGlyph(gid)) {
        return ytc::Error::CorruptedHeader;
      }
    } else {
      switch (op) {
        case ytc::kOpEnd:
          pos = streamLenOut;
          break;
        case ytc::kOpSetXY:
        case ytc::kOpSetStep:
        case ytc::kOpMoveRel16:
          if (pos + 4 > streamLenOut) {
            return ytc::Error::CorruptedHeader;
          }
          pos += 4;
          break;
        case ytc::kOpMoveRel:
          if (pos + 2 > streamLenOut) {
            return ytc::Error::CorruptedHeader;
          }
          pos += 2;
          break;
        case ytc::kOpStampU16:
          if (pos + 2 > streamLenOut) {
            return ytc::Error::CorruptedHeader;
          }
          if (!recordGlyph(readU16Le(streamOut + pos))) {
            return ytc::Error::CorruptedHeader;
          }
          pos += 2;
          break;
        case ytc::kOpStampAt:
          if (pos + 6 > streamLenOut) {
            return ytc::Error::CorruptedHeader;
          }
          if (!recordGlyph(readU16Le(streamOut + pos))) {
            return ytc::Error::CorruptedHeader;
          }
          pos += 6;
          break;
        case ytc::kOpStampAdvX:
        case ytc::kOpStampAdvY:
          if (pos + 3 > streamLenOut) {
            return ytc::Error::CorruptedHeader;
          }
          if (!recordGlyph(readU16Le(streamOut + pos))) {
            return ytc::Error::CorruptedHeader;
          }
          pos += 3;
          break;
        case ytc::kOpFillRect:
          if (pos + 9 > streamLenOut) {
            return ytc::Error::CorruptedHeader;
          }
          pos += 9;
          break;
        case ytc::kOpInlineBitmap: {
          if (pos + 8 > streamLenOut) {
            return ytc::Error::CorruptedHeader;
          }
          const uint16_t w = readU16Le(streamOut + pos + 4);
          const uint16_t h = readU16Le(streamOut + pos + 6);
          const size_t bytes = static_cast<size_t>(w) * ((static_cast<size_t>(h) + 7u) / 8u);
          if (pos + 8 + bytes > streamLenOut) {
            return ytc::Error::CorruptedHeader;
          }
          pos += 8 + bytes;
          break;
        }
        default:
          LOG_ERR("YTC", "Unknown glyph opcode 0x%02X", op);
          return ytc::Error::CorruptedHeader;
      }
    }
  }

  if (missingBlockCount > 1) {
    std::sort(pageMissingBlocks, pageMissingBlocks + missingBlockCount);
  }
  for (size_t i = 0; i < missingBlockCount; ++i) {
    const ytc::Error err = cacheGlyphBlock(pageMissingBlocks[i], pageNeededGlyphs, neededCount, pageStamp);
    if (err != ytc::Error::Ok) {
      return err;
    }
  }
  return ytc::Error::Ok;
}

ytc::Error YtcBook::blitUncachedGlyph(uint8_t* fb, const uint16_t stride, const int logicalWidth,
                                      const int logicalHeight, const uint16_t glyphId, const int x, const int y) {
  if (glyphId >= header.glyphCount || header.glyphBlockSize == 0) {
    return ytc::Error::CorruptedHeader;
  }
  const uint16_t blockIdx = static_cast<uint16_t>(glyphId / header.glyphBlockSize);
  const uint16_t targetSlot = static_cast<uint16_t>(glyphId % header.glyphBlockSize);
  const ytc::Error err = loadGlyphBlock(blockIdx);
  if (err != ytc::Error::Ok) {
    return err;
  }

  const uint8_t* blockBuf = glyphBlockBuffer.get();
  size_t pos = 0;
  for (uint16_t i = 0; i <= targetSlot; ++i) {
    ytc::GlyphHeader gh{};
    memcpy(&gh, blockBuf + pos, sizeof(gh));
    pos += sizeof(gh);
    const size_t dataLen = static_cast<size_t>(gh.width) * ((static_cast<size_t>(gh.height) + 7u) / 8u);
    if (i == targetSlot) {
      blitInkMaskPanelOrder(fb, stride, logicalWidth, logicalHeight, blockBuf + pos, gh.width, gh.height,
                            x + gh.xOffset, y + gh.yOffset);
      return ytc::Error::Ok;
    }
    pos += dataLen;
  }
  return ytc::Error::CorruptedHeader;
}

ytc::Error YtcBook::renderGlyphStream(uint8_t* fb, const uint16_t stride, const int logicalWidth,
                                      const int logicalHeight, const uint8_t* stream, const size_t streamLen,
                                      const int pageOx, const int pageOy) {
  if (!fb) {
    return ytc::Error::OutOfMemory;
  }
  const uint8_t* arena = cacheArena();

  memset(fb, 0xFF, static_cast<size_t>(logicalWidth) * stride);

  int32_t curX = 0;
  int32_t curY = 0;
  int16_t stepX = 0;
  int16_t stepY = 0;

  auto stamp = [&](const uint16_t gid, const int32_t x, const int32_t y) -> ytc::Error {
    if (const GlyphCacheSlot* slot = findCachedGlyph(gid)) {
      blitInkMaskPanelOrder(fb, stride, logicalWidth, logicalHeight, arena + slot->dataOffset, slot->width,
                            slot->height, pageOx + static_cast<int>(x) + slot->xOffset,
                            pageOy + static_cast<int>(y) + slot->yOffset);
      return ytc::Error::Ok;
    }
    return blitUncachedGlyph(fb, stride, logicalWidth, logicalHeight, gid, pageOx + static_cast<int>(x),
                             pageOy + static_cast<int>(y));
  };

  size_t pos = 0;
  while (pos < streamLen) {
    const uint8_t op = stream[pos++];
    if ((op & 0x80u) == 0) {
      const ytc::Error err = stamp(op, curX, curY);
      if (err != ytc::Error::Ok) {
        return err;
      }
      curX += stepX;
      curY += stepY;
    } else if ((op & 0xC0u) == 0x80u) {
      const uint16_t gid = static_cast<uint16_t>((op & 0x3Fu) << 8) | stream[pos++];
      const ytc::Error err = stamp(gid, curX, curY);
      if (err != ytc::Error::Ok) {
        return err;
      }
      curX += stepX;
      curY += stepY;
    } else {
      switch (op) {
        case ytc::kOpEnd:
          return ytc::Error::Ok;
        case ytc::kOpSetXY:
          curX = readU16Le(stream + pos);
          curY = readU16Le(stream + pos + 2);
          pos += 4;
          break;
        case ytc::kOpSetStep:
          stepX = readI16Le(stream + pos);
          stepY = readI16Le(stream + pos + 2);
          pos += 4;
          break;
        case ytc::kOpMoveRel:
          curX += static_cast<int8_t>(stream[pos]);
          curY += static_cast<int8_t>(stream[pos + 1]);
          pos += 2;
          break;
        case ytc::kOpMoveRel16:
          curX += readI16Le(stream + pos);
          curY += readI16Le(stream + pos + 2);
          pos += 4;
          break;
        case ytc::kOpStampU16: {
          const uint16_t gid = readU16Le(stream + pos);
          pos += 2;
          const ytc::Error err = stamp(gid, curX, curY);
          if (err != ytc::Error::Ok) {
            return err;
          }
          curX += stepX;
          curY += stepY;
          break;
        }
        case ytc::kOpStampAt: {
          const uint16_t gid = readU16Le(stream + pos);
          const uint16_t x = readU16Le(stream + pos + 2);
          const uint16_t y = readU16Le(stream + pos + 4);
          pos += 6;
          const ytc::Error err = stamp(gid, x, y);
          if (err != ytc::Error::Ok) {
            return err;
          }
          break;
        }
        case ytc::kOpStampAdvX: {
          const uint16_t gid = readU16Le(stream + pos);
          const int8_t adv = static_cast<int8_t>(stream[pos + 2]);
          pos += 3;
          const ytc::Error err = stamp(gid, curX, curY);
          if (err != ytc::Error::Ok) {
            return err;
          }
          curX += adv;
          break;
        }
        case ytc::kOpStampAdvY: {
          const uint16_t gid = readU16Le(stream + pos);
          const int8_t adv = static_cast<int8_t>(stream[pos + 2]);
          pos += 3;
          const ytc::Error err = stamp(gid, curX, curY);
          if (err != ytc::Error::Ok) {
            return err;
          }
          curY += adv;
          break;
        }
        case ytc::kOpFillRect: {
          const int x = pageOx + static_cast<int>(readU16Le(stream + pos));
          const int y = pageOy + static_cast<int>(readU16Le(stream + pos + 2));
          const int w = static_cast<int>(readU16Le(stream + pos + 4));
          const int h = static_cast<int>(readU16Le(stream + pos + 6));
          const bool black = stream[pos + 8] == 0;
          pos += 9;
          fillRectPanelOrder(fb, stride, logicalWidth, logicalHeight, x, y, w, h, black);
          break;
        }
        case ytc::kOpInlineBitmap: {
          const int ox = pageOx + static_cast<int>(readU16Le(stream + pos));
          const int oy = pageOy + static_cast<int>(readU16Le(stream + pos + 2));
          const uint16_t w = readU16Le(stream + pos + 4);
          const uint16_t h = readU16Le(stream + pos + 6);
          pos += 8;
          const size_t bytes = static_cast<size_t>(w) * ((static_cast<size_t>(h) + 7u) / 8u);
          blitInkMaskPanelOrder(fb, stride, logicalWidth, logicalHeight, stream + pos, w, h, ox, oy);
          pos += bytes;
          break;
        }
        default:
          return ytc::Error::CorruptedHeader;
      }
    }
  }
  return ytc::Error::Ok;
}

// -----------------------------------------------------------------------------
// Bitmap pages
// -----------------------------------------------------------------------------

ytc::Error YtcBook::loadBitmapPage(const uint32_t pageIndex, const ytc::PageInfo& page) {
  if (page.size < sizeof(ytc::BitmapRect)) {
    return ytc::Error::CorruptedHeader;
  }

  bool clusterHit = false;
  if (!seekCached(page.offset, clusterHit)) {
    return ytc::Error::ReadError;
  }

  ytc::BitmapRect rect{};
  if (file.read(&rect, sizeof(rect)) != static_cast<int>(sizeof(rect))) {
    return ytc::Error::ReadError;
  }
  if ((rect.oy & 7u) != 0 || rect.w == 0 || rect.h == 0 ||
      static_cast<uint32_t>(rect.ox) + rect.w > header.width ||
      static_cast<uint32_t>(rect.oy) + rect.h > header.height) {
    LOG_ERR("YTC", "Page %lu invalid bitmap rect (%u,%u %ux%u)", static_cast<unsigned long>(pageIndex), rect.ox,
            rect.oy, rect.w, rect.h);
    return ytc::Error::CorruptedHeader;
  }

  const size_t colBytes = (static_cast<size_t>(rect.h) + 7u) / 8u;
  const size_t bitmapSize = static_cast<size_t>(rect.w) * colBytes;
  if (!ensurePageBuffer(bitmapSize)) {
    return ytc::Error::OutOfMemory;
  }

  // Decode directly into the dedicated pageBuffer; glyph cache stays intact.
  pageBufferKind = PageBufferKind::Empty;
  loadedPageIndex = 0xFFFFFFFFu;

  const size_t bodyDisk = page.size - sizeof(ytc::BitmapRect);
  if (page.type == ytc::PageType::BitmapRaw) {
    if (bodyDisk != bitmapSize) {
      return ytc::Error::CorruptedHeader;
    }
    if (file.read(pageBuffer, bitmapSize) != static_cast<int>(bitmapSize)) {
      return ytc::Error::ReadError;
    }
  } else {
    if (!ensureInflateScratch()) {
      return ytc::Error::OutOfMemory;
    }
    bool ioError = false;
    int tinflStatus = 0;
    size_t decodedLen = 0;
    if (!inflateFromFile(file, bodyDisk, pageBuffer, bitmapSize, static_cast<tinfl_decompressor*>(inflateState.get()),
                         inflateBuffer.get(), kInflateChunk, ioError, tinflStatus, decodedLen)) {
      LOG_ERR("YTC", "Page %lu bitmap inflate failed: status=%d decoded=%lu expected=%lu",
              static_cast<unsigned long>(pageIndex), tinflStatus, static_cast<unsigned long>(decodedLen),
              static_cast<unsigned long>(bitmapSize));
      return ioError ? ytc::Error::ReadError : ytc::Error::DecodeFailed;
    }
    if (page.type == ytc::PageType::BitmapDelta && rect.w > 1) {
      undoColumnXorDelta(pageBuffer, rect.w, colBytes);
    }
  }

  pageBufferKind = PageBufferKind::Bitmap;
  loadedPageIndex = pageIndex;
  loadedBitmapRect = rect;
  return ytc::Error::Ok;
}

// -----------------------------------------------------------------------------
// Chapters
// -----------------------------------------------------------------------------

void YtcBook::readChapters() {
  chapters.clear();
  chaptersLoaded = true;
  chaptersBroken = false;
  if (!chaptersAvailable || header.chapterCount == 0) {
    return;
  }
  if (!ensureOpen()) {
    chaptersAvailable = false;
    chaptersBroken = true;
    return;
  }
  if (!file.seek64(header.chapterOffset)) {
    chaptersAvailable = false;
    chaptersBroken = true;
    return;
  }

  const size_t count = header.chapterCount > ytc::kMaxChapters ? ytc::kMaxChapters : header.chapterCount;
  chapters.reserve(count);
  char nameBuf[256];
  for (size_t i = 0; i < count; ++i) {
    ytc::ChapterHeader ch{};
    if (file.read(&ch, sizeof(ch)) != static_cast<int>(sizeof(ch))) {
      LOG_ERR("YTC", "Short chapter header at %u/%u", static_cast<unsigned>(i), static_cast<unsigned>(count));
      chaptersBroken = true;
      break;
    }
    std::string name;
    if (ch.nameLen > 0) {
      const size_t keep = ch.nameLen < sizeof(nameBuf) - 1 ? ch.nameLen : sizeof(nameBuf) - 1;
      if (file.read(nameBuf, keep) != static_cast<int>(keep)) {
        chaptersBroken = true;
        break;
      }
      nameBuf[keep] = '\0';
      name.assign(nameBuf, keep);
      if (ch.nameLen > keep) {
        const size_t skip = ch.nameLen - keep;
        if (!file.seekCur(static_cast<int64_t>(skip))) {
          chaptersBroken = true;
          break;
        }
      }
    }
    if (ch.startPage >= header.pageCount) {
      continue;
    }
    const uint32_t endPage = ch.endPage >= header.pageCount ? header.pageCount - 1 : ch.endPage;
    if (ch.startPage > endPage) {
      continue;
    }
    chapters.push_back(ts::ChapterInfo{std::move(name), ch.startPage, endPage, true});
  }
  chaptersAvailable = !chapters.empty();
  LOG_DBG("YTC", "Chapters: %u", static_cast<unsigned>(chapters.size()));
}

const std::vector<ts::ChapterInfo>& YtcBook::getChapters() {
  if (!chaptersLoaded) {
    readChapters();
  }
  return chapters;
}

// -----------------------------------------------------------------------------
// Page blitting, drawing, prefetching
// -----------------------------------------------------------------------------

bool YtcBook::blitPageInternal(Gfx& gfx, const uint32_t pageIndex, bool& prefetched, unsigned long& blitMs) {
  if (!opened) {
    error = ytc::Error::FileNotFound;
    return false;
  }

  auto fail = [this](const ytc::Error err) {
    pageBufferKind = PageBufferKind::Empty;
    loadedPageIndex = 0xFFFFFFFFu;
    closeFile();
    error = err;
    return false;
  };

  if (static_cast<int>(header.width) > gfx.width() || static_cast<int>(header.height) > gfx.height()) {
    LOG_ERR("YTC", "Book %ux%u larger than screen %dx%d", header.width, header.height, gfx.width(), gfx.height());
    return fail(ytc::Error::TooLarge);
  }

  const int pageOx = (gfx.width() - static_cast<int>(header.width)) / 2;
  const int pageOy = (gfx.height() - static_cast<int>(header.height)) / 2;

  // Fast path: page is already pre-rendered or decoded in pageBuffer.
  if (pageBuffer != nullptr && loadedPageIndex == pageIndex) {
    if (pageBufferKind == PageBufferKind::RenderedFrame && gfx.frameBuffer() != nullptr &&
        static_cast<int>(renderedFrameWidth) == gfx.width() && static_cast<int>(renderedFrameHeight) == gfx.height() &&
        renderedFrameStride == gfx.stride()) {
      prefetched = true;
      const uint32_t tBlit = millis();
      memcpy(gfx.frameBuffer(), pageBuffer, static_cast<size_t>(gfx.width()) * gfx.stride());
      blitMs = static_cast<unsigned long>(millis() - tBlit);
      error = ytc::Error::Ok;
      return true;
    }
    if (pageBufferKind == PageBufferKind::Bitmap) {
      prefetched = true;
      const uint32_t tBlit = millis();
      const bool fullFrame = pageOx == 0 && pageOy == 0 && loadedBitmapRect.ox == 0 && loadedBitmapRect.oy == 0 &&
                             static_cast<int>(loadedBitmapRect.w) == gfx.width() &&
                             static_cast<int>(loadedBitmapRect.h) == gfx.height();
      if (!fullFrame) {
        gfx.clear(false);
      }
      blitBitmapPanelOrder(gfx.frameBuffer(), gfx.stride(), gfx.width(), gfx.height(), pageBuffer, loadedBitmapRect,
                           pageOx, pageOy);
      blitMs = static_cast<unsigned long>(millis() - tBlit);
      error = ytc::Error::Ok;
      return true;
    }
  }

  ytc::PageInfo page{};
  const ytc::Error tableErr = readPageTableEntry(pageIndex, page);
  if (tableErr != ytc::Error::Ok) {
    return fail(tableErr);
  }
  if (!ensureOpen()) {
    return fail(ytc::Error::FileNotFound);
  }

  prefetched = false;
  if (page.type == ytc::PageType::GlyphChunk) {
    const uint8_t* stream = nullptr;
    size_t streamLen = 0;
    bool hadMiss = false;
    ytc::Error loadErr = warmGlyphPage(page, stream, streamLen, hadMiss);
    if (loadErr == ytc::Error::ReadError || loadErr == ytc::Error::FileNotFound) {
      LOG_INF("YTC", "Retry glyph page %lu after %s", static_cast<unsigned long>(pageIndex), ytc::errorName(loadErr));
      closeFile();
      clusterLruCount = 0;
      loadedChunkOffset = 0;
      loadedChunkRawSize = 0;
      loadedGlyphBlock = 0xFFFFFFFFu;
      loadedGlyphBlockRawSize = 0;
      if (!ensureOpen()) {
        return fail(ytc::Error::FileNotFound);
      }
      loadErr = warmGlyphPage(page, stream, streamLen, hadMiss);
    }
    if (loadErr != ytc::Error::Ok) {
      return fail(loadErr);
    }
    const uint32_t tBlit = millis();
    const ytc::Error renderErr =
        renderGlyphStream(gfx.frameBuffer(), gfx.stride(), gfx.width(), gfx.height(), stream, streamLen, pageOx, pageOy);
    blitMs = static_cast<unsigned long>(millis() - tBlit);
    if (renderErr != ytc::Error::Ok) {
      return fail(renderErr);
    }
    error = ytc::Error::Ok;
    return true;
  }

  // Bitmap page miss.
  ytc::Error loadErr = loadBitmapPage(pageIndex, page);
  if (loadErr == ytc::Error::ReadError || loadErr == ytc::Error::FileNotFound) {
    LOG_INF("YTC", "Retry bitmap page %lu after %s", static_cast<unsigned long>(pageIndex), ytc::errorName(loadErr));
    closeFile();
    clusterLruCount = 0;
    if (!ensureOpen()) {
      return fail(ytc::Error::FileNotFound);
    }
    loadErr = loadBitmapPage(pageIndex, page);
  }
  if (loadErr != ytc::Error::Ok) {
    return fail(loadErr);
  }

  const uint32_t tBlit = millis();
  const bool fullFrame = pageOx == 0 && pageOy == 0 && loadedBitmapRect.ox == 0 && loadedBitmapRect.oy == 0 &&
                         static_cast<int>(loadedBitmapRect.w) == gfx.width() &&
                         static_cast<int>(loadedBitmapRect.h) == gfx.height();
  if (!fullFrame) {
    gfx.clear(false);
  }
  blitBitmapPanelOrder(gfx.frameBuffer(), gfx.stride(), gfx.width(), gfx.height(), pageBuffer, loadedBitmapRect,
                       pageOx, pageOy);
  blitMs = static_cast<unsigned long>(millis() - tBlit);
  error = ytc::Error::Ok;
  return true;
}

bool YtcBook::blitPage(Gfx& gfx, const uint32_t pageIndex) {
  bool prefetched = false;
  unsigned long blitMs = 0;
  return blitPageInternal(gfx, pageIndex, prefetched, blitMs);
}

bool YtcBook::drawPage(Gfx& gfx, const uint32_t pageIndex, int& pagesUntilFullRefresh, const int refreshFrequency) {
  const uint32_t tPage = millis();
  bool prefetched = false;
  unsigned long blitMs = 0;
  if (!blitPageInternal(gfx, pageIndex, prefetched, blitMs)) {
    return false;
  }

  const char* mode = "fast";
  if (pagesUntilFullRefresh <= 1) {
    mode = "half";
    gfx.present(HalDisplay::HALF_REFRESH);
    pagesUntilFullRefresh = refreshFrequency;
  } else {
    gfx.present(HalDisplay::FAST_REFRESH);
    --pagesUntilFullRefresh;
  }

  LOG_INF("PERF", "ytc page %lu/%lu bw %s hit=%d mhz=%u blit=%lums total=%lums",
          static_cast<unsigned long>(pageIndex + 1), static_cast<unsigned long>(header.pageCount), mode,
          prefetched ? 1 : 0, static_cast<unsigned>(getCpuFrequencyMhz()), blitMs,
          static_cast<unsigned long>(millis() - tPage));
  return true;
}

void YtcBook::prefetchPage(const uint32_t targetPage, const int maxWidth, const int maxHeight) {
  if (!opened || targetPage >= header.pageCount) {
    return;
  }
  if (maxWidth > 0 && maxHeight > 0 &&
      (static_cast<int>(header.width) > maxWidth || static_cast<int>(header.height) > maxHeight)) {
    return;
  }
  if (pageBuffer != nullptr && loadedPageIndex == targetPage) {
    if (pageBufferKind == PageBufferKind::Bitmap) {
      return;
    }
    if (pageBufferKind == PageBufferKind::RenderedFrame && maxWidth > 0 && maxHeight > 0 &&
        renderedFrameWidth == static_cast<uint16_t>(maxWidth) &&
        renderedFrameHeight == static_cast<uint16_t>(maxHeight)) {
      return;
    }
  }
  ytc::PageInfo info{};
  if (readPageTableEntry(targetPage, info) != ytc::Error::Ok) {
    return;
  }
  if (!ensureOpen()) {
    return;
  }

  if (info.type == ytc::PageType::GlyphChunk) {
    const uint8_t* stream = nullptr;
    size_t streamLen = 0;
    bool hadMiss = false;
    const ytc::Error err = warmGlyphPage(info, stream, streamLen, hadMiss);
    if (err != ytc::Error::Ok) {
      LOG_DBG("YTC", "Prefetch glyph page %lu failed: %s", static_cast<unsigned long>(targetPage),
              ytc::errorName(err));
      if (err == ytc::Error::ReadError || err == ytc::Error::FileNotFound) {
        closeFile();
        clusterLruCount = 0;
      }
      return;
    }
    if (maxWidth > 0 && maxHeight > 0) {
      const uint16_t stride = static_cast<uint16_t>((maxHeight + 7) / 8);
      const size_t frameBytes = static_cast<size_t>(maxWidth) * stride;
      if (ensurePageBuffer(frameBytes)) {
        const int pageOx = (maxWidth - static_cast<int>(header.width)) / 2;
        const int pageOy = (maxHeight - static_cast<int>(header.height)) / 2;
        pageBufferKind = PageBufferKind::Empty;
        loadedPageIndex = 0xFFFFFFFFu;
        const ytc::Error renderErr =
            renderGlyphStream(pageBuffer, stride, maxWidth, maxHeight, stream, streamLen, pageOx, pageOy);
        if (renderErr == ytc::Error::Ok) {
          pageBufferKind = PageBufferKind::RenderedFrame;
          loadedPageIndex = targetPage;
          renderedFrameWidth = static_cast<uint16_t>(maxWidth);
          renderedFrameHeight = static_cast<uint16_t>(maxHeight);
          renderedFrameStride = stride;
        } else {
          LOG_DBG("YTC", "Prefetch render page %lu failed: %s", static_cast<unsigned long>(targetPage),
                  ytc::errorName(renderErr));
          if (renderErr == ytc::Error::ReadError || renderErr == ytc::Error::FileNotFound) {
            closeFile();
            clusterLruCount = 0;
          }
        }
      }
    }
    return;
  }

  const ytc::Error err = loadBitmapPage(targetPage, info);
  if (err != ytc::Error::Ok) {
    LOG_DBG("YTC", "Prefetch bitmap page %lu failed: %s", static_cast<unsigned long>(targetPage), ytc::errorName(err));
    if (err == ytc::Error::ReadError || err == ytc::Error::FileNotFound) {
      closeFile();
      clusterLruCount = 0;
    }
  }
}
