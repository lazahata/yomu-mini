#pragma once

#include <ChapterInfo.h>
#include <HalStorage.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "YtcTypes.h"

class Gfx;

// Streaming YTC v1 reader (embedded glyph dictionary + chunked glyph streams
// for text pages, and cropped pre-transposed 1-bit bitmaps for image pages).
// Uses a dedicated pageBuffer (borrowing ScratchHeap in PSRAM when available)
// for pre-rendered text frames / decoded bitmaps, kept separate from the
// dedicated LRU glyphCacheBuffer so bitmap pages do not evict cached glyphs.
class YtcBook {
 public:
  YtcBook() = default;
  ~YtcBook();

  YtcBook(const YtcBook&) = delete;
  YtcBook& operator=(const YtcBook&) = delete;

  // Path ends in ".ytc", case-insensitive.
  static bool hasExt(const char* path);

  ytc::Error open(const char* path);
  void close();
  bool isOpen() const { return opened; }

  uint32_t pageCount() const { return header.pageCount; }
  const char* title() const { return bookTitle; }
  ytc::Error lastErrorCode() const { return error; }
  const char* lastError() const { return ytc::errorName(error); }

  // True after getChapters() if the table was present but could not be read.
  bool chapterReadFailed() const { return chaptersBroken; }
  // Chapter table entries with ready = true (0-based inclusive page ranges).
  const std::vector<ts::ChapterInfo>& getChapters();

  // Paints the page with one black-and-white refresh. Caller must not present() on success.
  bool drawPage(Gfx& gfx, uint32_t pageIndex, int& pagesUntilFullRefresh, int refreshFrequency);

  // Decodes and blits pageIndex into gfx's framebuffer without presenting.
  bool blitPage(Gfx& gfx, uint32_t pageIndex);

  // Best-effort prefetch of targetPage into pageBuffer (warms glyph chunk + LRU
  // cache and pre-renders text pages, or decodes bitmaps for image pages) without
  // touching gfx's framebuffer.
  void prefetchPage(uint32_t targetPage, int maxWidth = 0, int maxHeight = 0);

 private:
  enum class PageBufferKind : uint8_t {
    Empty = 0,
    RenderedFrame,
    Bitmap,
  };

  struct GlyphCacheSlot {
    uint32_t stamp;
    uint16_t glyphId;
    uint16_t dataOffset;
    uint8_t width;
    uint8_t height;
    int8_t xOffset;
    int8_t yOffset;
  };
  static_assert(sizeof(GlyphCacheSlot) == 12, "GlyphCacheSlot must be 12 bytes");

  struct InflateStateDeleter {
    void operator()(void* ptr) const;
  };

  static constexpr uint16_t kCacheHashSize = 512;
  static constexpr uint16_t kMaxCacheSlots = 384;
  static constexpr uint16_t kEmptySlot = 0xFFFFu;
  static constexpr size_t kGlyphCacheBytes = 53248;  // 52 KB dedicated LRU glyph cache (PSRAM on X4C)

  char filepath[256]{};
  char bookTitle[128]{};
  HalFile file;
  ytc::Header header{};
  uint64_t cachedFileSize = 0;
  bool opened = false;
  ytc::Error error = ytc::Error::Ok;
  std::vector<ts::ChapterInfo> chapters;
  bool chaptersAvailable = false;
  bool chaptersLoaded = false;
  bool chaptersBroken = false;

  // Dedicated decoded/pre-rendered page buffer: holds a panel-order 1-bit frame
  // for prefetched text pages, or a decoded bitmap for Bitmap* pages. Normally
  // borrows ScratchHeap::data() (PSRAM); falls back to ownedPageBuf when
  // ScratchHeap is unreserved (host tests).
  uint8_t* pageBuffer = nullptr;
  size_t pageBufferCapacity = 0;
  std::unique_ptr<uint8_t[]> ownedPageBuf;
  size_t ownedPageBufCap = 0;

  // Dedicated 52 KB LRU glyph cache (hash table + slots + byte arena), kept
  // separate from pageBuffer so bitmap pages never evict cached glyphs.
  std::unique_ptr<uint8_t[]> glyphCacheBuffer;
  size_t glyphCacheCapacity = 0;

  // Lazily allocated on first use and reused across pages until close():
  //   chunkBuffer: 8 KB uncompressed glyph-stream chunk
  //   glyphBlockBuffer: 8 KB uncompressed glyph-dictionary block
  //   inflateBuffer: 4 KB compressed stream input chunk
  //   inflateState: ~11 KB tinfl_decompressor (PSRAM on X4C)
  std::unique_ptr<uint8_t[]> chunkBuffer;
  std::unique_ptr<uint8_t[]> glyphBlockBuffer;
  std::unique_ptr<uint8_t[]> inflateBuffer;
  std::unique_ptr<void, InflateStateDeleter> inflateState;

  PageBufferKind pageBufferKind = PageBufferKind::Empty;
  uint32_t loadedPageIndex = 0xFFFFFFFFu;
  uint16_t renderedFrameWidth = 0;
  uint16_t renderedFrameHeight = 0;
  uint16_t renderedFrameStride = 0;
  ytc::BitmapRect loadedBitmapRect{};

  bool glyphCacheInitialized = false;
  uint32_t loadedChunkOffset = 0;
  uint16_t loadedChunkRawSize = 0;
  uint32_t loadedGlyphBlock = 0xFFFFFFFFu;
  uint16_t loadedGlyphBlockRawSize = 0;
  uint16_t cacheSlotCount = 0;
  uint32_t cacheArenaUsed = 0;
  uint32_t cacheClock = 0;

  // Spatial page-table window: 8 behind / 119 ahead, 1 KB, O(1) in book length.
  static constexpr uint16_t kPageTableWindowSize = 128;
  static constexpr uint16_t kPageTableLookbehind = 8;
  ytc::PageTableEntry pageTableWindow[kPageTableWindowSize]{};
  uint32_t pageTableWindowStart = 0;
  uint16_t pageTableWindowCount = 0;

  // Spatial glyph-block-table window: 4 behind / 59 ahead, 512 B, O(1) in dict size.
  static constexpr uint16_t kGlyphBlockWindowSize = 64;
  static constexpr uint16_t kGlyphBlockLookbehind = 4;
  ytc::GlyphBlockEntry glyphBlockWindow[kGlyphBlockWindowSize]{};
  uint32_t glyphBlockWindowStart = 0;
  uint16_t glyphBlockWindowCount = 0;

  // Scratch lists for warmGlyphPage (kept off the main task stack).
  static constexpr size_t kMaxPageNeededGlyphs = 256;
  static constexpr size_t kMaxPageMissingBlocks = 128;
  uint16_t pageNeededGlyphs[kMaxPageNeededGlyphs]{};
  uint16_t pageMissingBlocks[kMaxPageMissingBlocks]{};

  // FAT cluster LRU keyed by absolute file offset (covers chunks, bitmaps, blocks).
  static constexpr uint16_t kClusterLruSize = 32;
  struct ClusterLruSlot {
    uint32_t offset;
    uint32_t cluster;
  };
  ClusterLruSlot clusterLru[kClusterLruSize]{};
  uint8_t clusterLruCount = 0;

  void resetCache();
  bool ensurePageBuffer(size_t needed);
  bool ensureGlyphCacheBuffer();
  bool ensureChunkBuffer();
  bool ensureGlyphBlockBuffer();
  bool ensureInflateScratch();

  bool ensureOpen();
  void closeFile();
  bool seekCached(uint32_t offset, bool& clusterHit);
  uint32_t clusterLruLookup(uint32_t offset);
  void clusterLruRemember(uint32_t offset, uint32_t cluster);

  ytc::Error readHeader();
  ytc::Error readTitle();
  bool ensurePageTableWindow(uint32_t pageIndex);
  ytc::Error readPageTableEntry(uint32_t pageIndex, ytc::PageInfo& info);
  bool ensureGlyphBlockWindow(uint16_t blockIndex);
  ytc::Error readGlyphBlockEntry(uint16_t blockIndex, ytc::GlyphBlockEntry& entry);

  // Glyph LRU cache helpers (all live inside glyphCacheBuffer).
  uint16_t* cacheHashTable() const;
  GlyphCacheSlot* cacheSlots() const;
  uint8_t* cacheArena() const;
  size_t cacheArenaCapacity() const;
  void initGlyphCache();
  void rebuildCacheHash();
  GlyphCacheSlot* findCachedGlyph(uint16_t glyphId);
  bool compactGlyphCache(uint32_t pinnedMinStamp, size_t neededBytes);
  bool insertCachedGlyph(uint16_t glyphId, const ytc::GlyphHeader& gh, const uint8_t* data, size_t len,
                         uint32_t stamp, uint32_t pinnedMinStamp);

  ytc::Error ensurePageChunkLoaded(const ytc::PageInfo& page, const uint8_t*& streamOut, size_t& streamLenOut);
  ytc::Error loadGlyphBlock(uint16_t blockIndex);
  ytc::Error cacheGlyphBlock(uint16_t blockIndex, const uint16_t* neededGlyphs, size_t neededCount,
                             uint32_t pinnedStamp);
  ytc::Error warmGlyphPage(const ytc::PageInfo& page, const uint8_t*& streamOut, size_t& streamLenOut,
                           bool& hadCacheMiss);
  ytc::Error renderGlyphStream(uint8_t* fb, uint16_t stride, int logicalWidth, int logicalHeight,
                               const uint8_t* stream, size_t streamLen, int pageOx, int pageOy);
  ytc::Error blitUncachedGlyph(uint8_t* fb, uint16_t stride, int logicalWidth, int logicalHeight, uint16_t glyphId,
                               int x, int y);

  ytc::Error loadBitmapPage(uint32_t pageIndex, const ytc::PageInfo& page);
  bool blitPageInternal(Gfx& gfx, uint32_t pageIndex, bool& prefetched, unsigned long& blitMs);
  void readChapters();
};
