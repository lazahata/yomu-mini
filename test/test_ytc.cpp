#include <Gfx.h>
#include <HalStorage.h>
#include <ScratchHeap.h>
#include <YtcBook.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int gTestsRun = 0;

#define RUN_TEST(fn)                                     \
  do {                                                   \
    fn();                                                \
    ++gTestsRun;                                         \
    std::printf("  [PASS] %s\n", #fn);                   \
  } while (0)

struct TempFile {
  std::string path;
  explicit TempFile(const char* name) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "/tmp/yomu_test_%d_%s", static_cast<int>(getpid()), name);
    path = buf;
  }
  ~TempFile() { std::remove(path.c_str()); }

  void writeBytes(const std::vector<uint8_t>& data) const {
    FILE* fp = std::fopen(path.c_str(), "wb");
    assert(fp != nullptr);
    if (!data.empty()) {
      assert(std::fwrite(data.data(), 1, data.size(), fp) == data.size());
    }
    std::fclose(fp);
  }
};

// Raw-DEFLATE stored-block encoder (BTYPE=00), handles arbitrary lengths.
std::vector<uint8_t> rawDeflateStored(const std::vector<uint8_t>& src) {
  std::vector<uint8_t> out;
  size_t off = 0;
  do {
    const size_t chunk = std::min<size_t>(src.size() - off, 65535);
    const bool last = (off + chunk == src.size());
    out.push_back(last ? 0x01 : 0x00);
    const uint16_t len = static_cast<uint16_t>(chunk);
    const uint16_t nlen = static_cast<uint16_t>(~len);
    out.push_back(static_cast<uint8_t>(len & 0xFF));
    out.push_back(static_cast<uint8_t>(len >> 8));
    out.push_back(static_cast<uint8_t>(nlen & 0xFF));
    out.push_back(static_cast<uint8_t>(nlen >> 8));
    out.insert(out.end(), src.begin() + static_cast<std::ptrdiff_t>(off),
               src.begin() + static_cast<std::ptrdiff_t>(off + chunk));
    off += chunk;
  } while (off < src.size());
  return out;
}

// Raw-DEFLATE fixed-Huffman encoder (BTYPE=01) for genuine Huffman decoding coverage.
std::vector<uint8_t> rawDeflateFixedHuffman(const std::vector<uint8_t>& src) {
  std::vector<uint8_t> out;
  uint32_t bitBuf = 0;
  int bitCount = 0;
  auto pushBits = [&](uint32_t bits, int count) {
    bitBuf |= (bits << bitCount);
    bitCount += count;
    while (bitCount >= 8) {
      out.push_back(static_cast<uint8_t>(bitBuf & 0xFF));
      bitBuf >>= 8;
      bitCount -= 8;
    }
  };
  auto pushRev = [&](uint32_t code, int len) {
    uint32_t rev = 0;
    for (int i = 0; i < len; ++i) {
      rev = (rev << 1) | ((code >> i) & 1u);
    }
    pushBits(rev, len);
  };
  // BFINAL=1, BTYPE=01 (fixed Huffman)
  pushBits(1, 1);
  pushBits(1, 2);
  for (uint8_t b : src) {
    if (b <= 143) {
      pushRev(0x30u + b, 8);
    } else {
      pushRev(0x190u + (b - 144u), 9);
    }
  }
  // End-of-block symbol 256 -> 7 zero bits
  pushRev(0, 7);
  if (bitCount > 0) {
    out.push_back(static_cast<uint8_t>(bitBuf & 0xFF));
  }
  return out;
}

// Pack a 1-bit ink mask (true = black) in YTC column-major order:
// column x (0..w-1), colBytes = ceil(h/8), MSB = top pixel (y=0).
std::vector<uint8_t> packInkColumns(int w, int h, const std::vector<std::pair<int, int>>& blackPixels) {
  const int colBytes = (h + 7) / 8;
  std::vector<uint8_t> data(static_cast<size_t>(w) * static_cast<size_t>(colBytes), 0x00);
  for (const auto& [x, y] : blackPixels) {
    assert(x >= 0 && x < w && y >= 0 && y < h);
    data[static_cast<size_t>(x) * colBytes + static_cast<size_t>(y >> 3)] |=
        static_cast<uint8_t>(0x80u >> (y & 7));
  }
  return data;
}

// Pack a 1-bit bitmap (white=1, black=0) in YTC column-major order.
std::vector<uint8_t> packBitmapColumns(int w, int h, const std::vector<std::pair<int, int>>& blackPixels) {
  const int colBytes = (h + 7) / 8;
  std::vector<uint8_t> data(static_cast<size_t>(w) * static_cast<size_t>(colBytes), 0xFF);
  for (const auto& [x, y] : blackPixels) {
    assert(x >= 0 && x < w && y >= 0 && y < h);
    data[static_cast<size_t>(x) * colBytes + static_cast<size_t>(y >> 3)] &=
        static_cast<uint8_t>(~(0x80u >> (y & 7)));
  }
  return data;
}

// Forward column-XOR delta: col[x] ^= col[x-1] (right-to-left so each reads previous original col).
std::vector<uint8_t> encodeColumnDelta(const std::vector<uint8_t>& cols, int w, int colBytes) {
  std::vector<uint8_t> out = cols;
  for (int x = w - 1; x >= 1; --x) {
    for (int b = 0; b < colBytes; ++b) {
      out[static_cast<size_t>(x) * colBytes + b] ^= out[static_cast<size_t>(x - 1) * colBytes + b];
    }
  }
  return out;
}

void appendLe16(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFF));
  out.push_back(static_cast<uint8_t>(v >> 8));
}

void appendStruct(std::vector<uint8_t>& out, const void* ptr, size_t size) {
  const auto* p = static_cast<const uint8_t*>(ptr);
  out.insert(out.end(), p, p + size);
}

struct GlyphSpec {
  uint8_t width = 0;
  uint8_t height = 0;
  int8_t xOffset = 0;
  int8_t yOffset = 0;
  std::vector<std::pair<int, int>> pixels;
};

struct GlyphBlockSpec {
  std::vector<GlyphSpec> glyphs;
  bool raw = true;
  bool delta = false;
};

struct GlyphChunkSpec {
  std::vector<std::vector<uint8_t>> subStreams;
  bool deflate = false;
};

struct BitmapPageSpec {
  ytc::PageType type = ytc::PageType::BitmapRaw;
  uint16_t ox = 0;
  uint16_t oy = 0;
  uint16_t w = 0;
  uint16_t h = 0;
  std::vector<std::pair<int, int>> blackPixels;
};

struct ChapterSpec {
  uint32_t startPage = 0;
  uint32_t endPage = 0;
  std::string title;
};

struct YtcBuilder {
  uint16_t width = 480;
  uint16_t height = 800;
  uint8_t glyphBlockSize = 64;
  std::string title;
  std::vector<GlyphBlockSpec> glyphBlocks;
  std::vector<ChapterSpec> chapters;

  struct Item {
    bool isChunk = true;
    GlyphChunkSpec chunk;
    BitmapPageSpec bitmap;
  };
  std::vector<Item> items;

  void addGlyphChunk(const std::vector<std::vector<uint8_t>>& subStreams, bool deflate) {
    Item it;
    it.isChunk = true;
    it.chunk = {subStreams, deflate};
    items.push_back(std::move(it));
  }

  void addBitmapPage(ytc::PageType type, uint16_t ox, uint16_t oy, uint16_t w, uint16_t h,
                     const std::vector<std::pair<int, int>>& blackPixels) {
    Item it;
    it.isChunk = false;
    it.bitmap = {type, ox, oy, w, h, blackPixels};
    items.push_back(std::move(it));
  }

  std::vector<uint8_t> build() const {
    uint32_t totalGlyphs = 0;
    for (const auto& b : glyphBlocks) {
      totalGlyphs += static_cast<uint32_t>(b.glyphs.size());
    }
    uint32_t totalPages = 0;
    for (const auto& it : items) {
      totalPages += it.isChunk ? static_cast<uint32_t>(it.chunk.subStreams.size()) : 1u;
    }

    ytc::Header hdr{};
    hdr.magic = ytc::YTC_MAGIC;
    hdr.versionMajor = ytc::YTC_VERSION_MAJOR;
    hdr.versionMinor = ytc::YTC_VERSION_MINOR;
    hdr.flags = 0;
    hdr.width = width;
    hdr.height = height;
    hdr.pageCount = totalPages;
    hdr.chapterCount = static_cast<uint16_t>(chapters.size());
    hdr.glyphCount = static_cast<uint16_t>(totalGlyphs);
    hdr.glyphBlockCount = static_cast<uint16_t>(glyphBlocks.size());
    hdr.glyphBlockSize = glyphBlockSize;
    hdr.titleLen = static_cast<uint16_t>(title.size());

    std::vector<uint8_t> file(sizeof(ytc::Header), 0);
    file.insert(file.end(), title.begin(), title.end());

    // Glyph block table
    hdr.glyphBlockTableOffset = glyphBlocks.empty() ? 0 : static_cast<uint32_t>(file.size());
    std::vector<ytc::GlyphBlockEntry> blockEntries(glyphBlocks.size());
    file.resize(file.size() + blockEntries.size() * sizeof(ytc::GlyphBlockEntry), 0);

    // Page table
    hdr.pageTableOffset = static_cast<uint32_t>(file.size());
    std::vector<ytc::PageTableEntry> pageEntries(totalPages);
    file.resize(file.size() + pageEntries.size() * sizeof(ytc::PageTableEntry), 0);

    // Chapters
    if (!chapters.empty()) {
      hdr.chapterOffset = static_cast<uint32_t>(file.size());
      for (const auto& c : chapters) {
        ytc::ChapterHeader ch{};
        ch.startPage = c.startPage;
        ch.endPage = c.endPage;
        ch.nameLen = static_cast<uint16_t>(c.title.size());
        appendStruct(file, &ch, sizeof(ch));
        file.insert(file.end(), c.title.begin(), c.title.end());
      }
    }

    hdr.dataOffset = static_cast<uint32_t>(file.size());

    // Glyph block payloads
    for (size_t i = 0; i < glyphBlocks.size(); ++i) {
      const auto& b = glyphBlocks[i];
      std::vector<uint8_t> rawBlock;
      for (const auto& g : b.glyphs) {
        ytc::GlyphHeader gh{g.width, g.height, g.xOffset, g.yOffset};
        appendStruct(rawBlock, &gh, sizeof(gh));
        std::vector<uint8_t> ink = packInkColumns(g.width, g.height, g.pixels);
        if (b.delta && g.width > 1 && g.height > 0) {
          ink = encodeColumnDelta(ink, g.width, (g.height + 7) / 8);
        }
        rawBlock.insert(rawBlock.end(), ink.begin(), ink.end());
      }
      const std::vector<uint8_t> disk = b.raw ? rawBlock : rawDeflateFixedHuffman(rawBlock);
      uint16_t rawSizeAndFlags = static_cast<uint16_t>(rawBlock.size() & ytc::kGlyphBlockSizeMask);
      if (b.raw) {
        rawSizeAndFlags |= ytc::kGlyphBlockFlagRaw;
      }
      if (b.delta) {
        rawSizeAndFlags |= ytc::kGlyphBlockFlagDelta;
      }
      blockEntries[i].offset = static_cast<uint32_t>(file.size());
      blockEntries[i].diskSize = static_cast<uint16_t>(disk.size());
      blockEntries[i].rawSizeAndFlags = rawSizeAndFlags;
      file.insert(file.end(), disk.begin(), disk.end());
    }

    // Page payloads (multi-page glyph chunks and bitmap pages)
    size_t pageIdx = 0;
    for (const auto& it : items) {
      if (it.isChunk) {
        std::vector<uint8_t> rawChunk;
        appendLe16(rawChunk, static_cast<uint16_t>(it.chunk.subStreams.size()));
        for (const auto& sub : it.chunk.subStreams) {
          appendLe16(rawChunk, static_cast<uint16_t>(sub.size()));
        }
        for (const auto& sub : it.chunk.subStreams) {
          rawChunk.insert(rawChunk.end(), sub.begin(), sub.end());
        }
        const std::vector<uint8_t> body = it.chunk.deflate ? rawDeflateFixedHuffman(rawChunk) : rawChunk;
        ytc::ChunkHeader ch{};
        ch.rawSize = static_cast<uint16_t>(rawChunk.size());
        ch.flags = it.chunk.deflate ? ytc::kChunkFlagDeflate : 0;
        ch.reserved = 0;

        const uint32_t chunkOffset = static_cast<uint32_t>(file.size());
        appendStruct(file, &ch, sizeof(ch));
        file.insert(file.end(), body.begin(), body.end());
        const uint32_t chunkDiskSize = static_cast<uint32_t>(sizeof(ch) + body.size());

        for (size_t subIdx = 0; subIdx < it.chunk.subStreams.size(); ++subIdx) {
          pageEntries[pageIdx].offset = chunkOffset;
          pageEntries[pageIdx].meta = (static_cast<uint32_t>(ytc::PageType::GlyphChunk) << 28) |
                                      (static_cast<uint32_t>(subIdx & 0xFFu) << 20) |
                                      (chunkDiskSize & 0xFFFFFu);
          ++pageIdx;
        }
      } else {
        const auto& bm = it.bitmap;
        std::vector<uint8_t> payload;
        ytc::BitmapRect rect{bm.ox, bm.oy, bm.w, bm.h};
        appendStruct(payload, &rect, sizeof(rect));
        std::vector<uint8_t> cols = packBitmapColumns(bm.w, bm.h, bm.blackPixels);
        const int colBytes = (bm.h + 7) / 8;
        if (bm.type == ytc::PageType::BitmapDelta) {
          cols = encodeColumnDelta(cols, bm.w, colBytes);
          const auto comp = rawDeflateStored(cols);
          payload.insert(payload.end(), comp.begin(), comp.end());
        } else if (bm.type == ytc::PageType::BitmapDeflate) {
          const auto comp = rawDeflateStored(cols);
          payload.insert(payload.end(), comp.begin(), comp.end());
        } else {
          payload.insert(payload.end(), cols.begin(), cols.end());
        }
        pageEntries[pageIdx].offset = static_cast<uint32_t>(file.size());
        pageEntries[pageIdx].meta =
            (static_cast<uint32_t>(bm.type) << 28) | (static_cast<uint32_t>(payload.size()) & 0x0FFFFFFFu);
        file.insert(file.end(), payload.begin(), payload.end());
        ++pageIdx;
      }
    }

    // Patch header and tables
    std::memcpy(file.data(), &hdr, sizeof(hdr));
    if (!blockEntries.empty()) {
      std::memcpy(file.data() + hdr.glyphBlockTableOffset, blockEntries.data(),
                  blockEntries.size() * sizeof(ytc::GlyphBlockEntry));
    }
    if (!pageEntries.empty()) {
      std::memcpy(file.data() + hdr.pageTableOffset, pageEntries.data(),
                  pageEntries.size() * sizeof(ytc::PageTableEntry));
    }
    return file;
  }
};

void testHasExt() {
  assert(YtcBook::hasExt("book.ytc"));
  assert(YtcBook::hasExt("/books/NOVEL.YTC"));
  assert(YtcBook::hasExt("a.YtC"));
  assert(!YtcBook::hasExt("book.xtc"));
  assert(!YtcBook::hasExt("book.epub"));
  assert(!YtcBook::hasExt(".yt"));
  assert(!YtcBook::hasExt(""));
  assert(!YtcBook::hasExt(nullptr));
}

void testHeaderValidation() {
  TempFile tf("invalid.ytc");

  // File not found
  {
    YtcBook book;
    assert(book.open("/tmp/yomu_definitely_missing_12345.ytc") == ytc::Error::FileNotFound);
  }

  // Too small
  tf.writeBytes({0x59, 0x54, 0x43, 0x00});
  {
    YtcBook book;
    assert(book.open(tf.path.c_str()) == ytc::Error::ReadError);
  }

  // Bad magic
  {
    std::vector<uint8_t> data(sizeof(ytc::Header), 0);
    data[0] = 'X';
    tf.writeBytes(data);
    YtcBook book;
    assert(book.open(tf.path.c_str()) == ytc::Error::InvalidMagic);
  }

  // Unsupported version
  {
    ytc::Header h{};
    h.magic = ytc::YTC_MAGIC;
    h.versionMajor = 2;
    h.versionMinor = 0;
    std::vector<uint8_t> data(sizeof(h));
    std::memcpy(data.data(), &h, sizeof(h));
    tf.writeBytes(data);
    YtcBook book;
    assert(book.open(tf.path.c_str()) == ytc::Error::InvalidVersion);
  }

  // Zero pageCount -> CorruptedHeader
  {
    ytc::Header h{};
    h.magic = ytc::YTC_MAGIC;
    h.versionMajor = ytc::YTC_VERSION_MAJOR;
    h.versionMinor = ytc::YTC_VERSION_MINOR;
    h.width = 480;
    h.height = 800;
    h.pageCount = 0;
    std::vector<uint8_t> data(sizeof(h));
    std::memcpy(data.data(), &h, sizeof(h));
    tf.writeBytes(data);
    YtcBook book;
    assert(book.open(tf.path.c_str()) == ytc::Error::CorruptedHeader);
  }

  // Page dimensions larger than screen -> TooLarge on blitPage
  {
    YtcBuilder b;
    b.width = 528;
    b.height = 792;
    b.addGlyphChunk({{ytc::kOpEnd}}, false);
    tf.writeBytes(b.build());
    YtcBook book;
    assert(book.open(tf.path.c_str()) == ytc::Error::Ok);
    Gfx gfx(480, 800);
    assert(!book.blitPage(gfx, 0));
    assert(book.lastErrorCode() == ytc::Error::TooLarge);
  }
}

void testGlyphOpcodesAndOrientation() {
  TempFile tf("opcodes.ytc");

  // Asymmetric glyphs so any 90°-CW / X-flip / Y-flip / bit-order error fails.
  // Glyph 0: 5x9 with 3 asymmetric pixels: (0,0), (4,1), (2,8), offsets (+1, -2)
  GlyphSpec g0{5, 9, 1, -2, {{0, 0}, {4, 1}, {2, 8}}};
  // Glyph 1: 3x5 with offsets (0, 0), pixels (0,0) and (2,4)
  GlyphSpec g1{3, 5, 0, 0, {{0, 0}, {2, 4}}};
  // Glyph 130 (block 2, offset 2): 2x2 solid
  GlyphSpec g130{2, 2, 0, 0, {{0, 0}, {1, 0}, {0, 1}, {1, 1}}};
  // Glyph 131 (block 2, offset 3): 4x3 with pixels (0,0), (3,2)
  GlyphSpec g131{4, 3, 0, 0, {{0, 0}, {3, 2}}};

  YtcBuilder b;
  b.width = 480;
  b.height = 800;
  b.glyphBlockSize = 64;
  b.title = "Test YTC Title";

  // Block 0 (raw): 64 glyphs
  GlyphBlockSpec blk0;
  blk0.raw = true;
  blk0.delta = false;
  blk0.glyphs.push_back(g0);
  blk0.glyphs.push_back(g1);
  blk0.glyphs.resize(64);
  // Block 1 (DEFLATE): 64 empty glyphs
  GlyphBlockSpec blk1;
  blk1.raw = false;
  blk1.delta = false;
  blk1.glyphs.resize(64);
  // Block 2 (DEFLATE + DELTA): g130 at 130, g131 at 131
  GlyphBlockSpec blk2;
  blk2.raw = false;
  blk2.delta = true;
  blk2.glyphs.resize(4);
  blk2.glyphs[2] = g130;
  blk2.glyphs[3] = g131;
  b.glyphBlocks = {blk0, blk1, blk2};

  // Sub-page 0 in chunk 0 (DEFLATE): exercises all opcodes
  std::vector<uint8_t> s0;
  // SetStep (20, 0)
  s0.push_back(ytc::kOpSetStep);
  appendLe16(s0, 20);
  appendLe16(s0, 0);
  // SetXY (100, 13) — non-8-aligned y!
  s0.push_back(ytc::kOpSetXY);
  appendLe16(s0, 100);
  appendLe16(s0, 13);
  // 1-byte glyphId 0 -> draws g0 at (100, 13), cursor -> (120, 13)
  s0.push_back(0x00);
  // MoveRel (-5, +30) -> cursor (115, 43)
  s0.push_back(ytc::kOpMoveRel);
  s0.push_back(static_cast<uint8_t>(static_cast<int8_t>(-5)));
  s0.push_back(static_cast<uint8_t>(30));
  // 1-byte glyphId 1 -> draws g1 at (115, 43), cursor -> (135, 43)
  s0.push_back(0x01);
  // MoveRel16 (+10, -3) -> cursor (145, 40) (8-aligned y!)
  s0.push_back(ytc::kOpMoveRel16);
  appendLe16(s0, 10);
  appendLe16(s0, static_cast<uint16_t>(static_cast<int16_t>(-3)));
  // 2-byte 14-bit glyphId 130 (0x8000 | 130) -> draws g130 at (145, 40), cursor -> (165, 40)
  s0.push_back(static_cast<uint8_t>(0x80u | (130u >> 8)));
  s0.push_back(static_cast<uint8_t>(130u & 0xFFu));
  // StampU16 (131) -> draws g131 at (165, 40), cursor -> (185, 40)
  s0.push_back(ytc::kOpStampU16);
  appendLe16(s0, 131);
  // StampAt (130, 0, 0) -> draws g130 at (0, 0), cursor unchanged (185, 40)
  s0.push_back(ytc::kOpStampAt);
  appendLe16(s0, 130);
  appendLe16(s0, 0);
  appendLe16(s0, 0);
  // StampAt (130, 478, 798) -> draws g130 at bottom-right corner
  s0.push_back(ytc::kOpStampAt);
  appendLe16(s0, 130);
  appendLe16(s0, 478);
  appendLe16(s0, 798);
  // StampAdvX (1, +12) -> draws g1 at (185, 40), cursor -> (197, 40)
  s0.push_back(ytc::kOpStampAdvX);
  appendLe16(s0, 1);
  s0.push_back(static_cast<uint8_t>(12));
  // StampAdvY (1, +16) -> draws g1 at (197, 40), cursor -> (197, 56)
  s0.push_back(ytc::kOpStampAdvY);
  appendLe16(s0, 1);
  s0.push_back(static_cast<uint8_t>(16));
  // 1-byte glyphId 1 at (197, 56)
  s0.push_back(0x01);
  // FillRect (250, 100, 10, 6, 0=black), then punch a white hole (252, 102, 4, 2, 1=white)
  s0.push_back(ytc::kOpFillRect);
  appendLe16(s0, 250);
  appendLe16(s0, 100);
  appendLe16(s0, 10);
  appendLe16(s0, 6);
  s0.push_back(0);
  s0.push_back(ytc::kOpFillRect);
  appendLe16(s0, 252);
  appendLe16(s0, 102);
  appendLe16(s0, 4);
  appendLe16(s0, 2);
  s0.push_back(1);
  // InlineBitmap at (300, 120) [oy=120 is mult of 8], 6x10 with 3 asymmetric pixels
  const std::vector<std::pair<int, int>> inlinePx = {{0, 0}, {5, 1}, {3, 9}};
  const auto inlineInk = packInkColumns(6, 10, inlinePx);
  s0.push_back(ytc::kOpInlineBitmap);
  appendLe16(s0, 300);
  appendLe16(s0, 120);
  appendLe16(s0, 6);
  appendLe16(s0, 10);
  s0.insert(s0.end(), inlineInk.begin(), inlineInk.end());
  s0.push_back(ytc::kOpEnd);

  // Sub-page 1 in the SAME chunk (tests multi-page chunk indexing)
  std::vector<uint8_t> s1;
  s1.push_back(ytc::kOpStampAt);
  appendLe16(s1, 130);
  appendLe16(s1, 50);
  appendLe16(s1, 60);
  s1.push_back(ytc::kOpEnd);

  b.addGlyphChunk({s0, s1}, true);
  tf.writeBytes(b.build());

  YtcBook book;
  assert(book.open(tf.path.c_str()) == ytc::Error::Ok);
  assert(book.pageCount() == 2);
  assert(std::string(book.title()) == "Test YTC Title");

  Gfx gfx(480, 800);
  assert(book.blitPage(gfx, 0));

  Gfx expected(480, 800);
  auto drawRef = [&](const GlyphSpec& g, int cx, int cy) {
    for (const auto& [px, py] : g.pixels) {
      expected.drawPixel(cx + g.xOffset + px, cy + g.yOffset + py, true);
    }
  };
  drawRef(g0, 100, 13);
  drawRef(g1, 115, 43);
  drawRef(g130, 145, 40);
  drawRef(g131, 165, 40);
  drawRef(g130, 0, 0);
  drawRef(g130, 478, 798);
  drawRef(g1, 185, 40);
  drawRef(g1, 197, 40);
  drawRef(g1, 197, 56);
  expected.fillRect(250, 100, 10, 6, true);
  expected.fillRect(252, 102, 4, 2, false);
  for (const auto& [px, py] : inlinePx) {
    expected.drawPixel(300 + px, 120 + py, true);
  }

  assert(std::memcmp(gfx.frameBuffer(), expected.frameBuffer(),
                     static_cast<size_t>(gfx.stride()) * static_cast<size_t>(gfx.fbHeight())) == 0);

  // Also verify pre-rendered text prefetch (RenderedFrame path) produces the
  // exact same pixels as direct rendering, even with FillRect & InlineBitmap.
  {
    YtcBook prefBook;
    assert(prefBook.open(tf.path.c_str()) == ytc::Error::Ok);
    prefBook.prefetchPage(0, 480, 800);
    Gfx prefGfx(480, 800);
    assert(prefBook.blitPage(prefGfx, 0));
    assert(std::memcmp(prefGfx.frameBuffer(), expected.frameBuffer(),
                       static_cast<size_t>(prefGfx.stride()) * static_cast<size_t>(prefGfx.fbHeight())) == 0);
  }

  // Also check sub-page 1 from the same chunk (cache hit on chunk!)
  assert(book.blitPage(gfx, 1));
  assert(gfx.countBlackPixels() == 4);
  assert(gfx.isBlack(50, 60) && gfx.isBlack(51, 61));
}

void testGlyphBlockDeltaAndLruEviction() {
  TempFile tf("lru.ytc");

  // 80 large glyphs (24x240 => 720 B each; 80 * 720 = 57600 B > ~43 KB arena inside 48 KB cache).
  // Split across 2 pages so page 1 + page 2 exceed cache and force eviction + compaction of glyph 0.
  YtcBuilder b;
  b.glyphBlockSize = 10;  // 10 * 724 = 7240 B <= kMaxGlyphBlockRaw (8192 B)
  for (int blk = 0; blk < 8; ++blk) {
    GlyphBlockSpec bs;
    bs.raw = (blk % 2 == 0);
    bs.delta = true;
    for (int j = 0; j < 10; ++j) {
      const int id = blk * 10 + j;
      GlyphSpec g{24, 240, 0, 0, {{id % 24, (id * 3) % 240}, {(id + 7) % 24, (id * 5 + 11) % 240}}};
      bs.glyphs.push_back(g);
    }
    b.glyphBlocks.push_back(bs);
  }

  auto makeGlyphListPage = [](uint16_t from, uint16_t to, uint16_t x, uint16_t y) {
    std::vector<uint8_t> s;
    s.push_back(ytc::kOpSetXY);
    appendLe16(s, x);
    appendLe16(s, y);
    for (uint16_t id = from; id < to; ++id) {
      s.push_back(ytc::kOpStampU16);
      appendLe16(s, id);
    }
    s.push_back(ytc::kOpEnd);
    return s;
  };

  b.addGlyphChunk({makeGlyphListPage(0, 1, 10, 20), makeGlyphListPage(1, 40, 50, 50),
                   makeGlyphListPage(40, 80, 50, 50)},
                  false);
  tf.writeBytes(b.build());

  assert(ScratchHeap::reserve(480, 800));
  YtcBook book;
  assert(book.open(tf.path.c_str()) == ytc::Error::Ok);

  Gfx gfx0(480, 800);
  assert(book.blitPage(gfx0, 0));
  assert(gfx0.countBlackPixels() == 2);
  assert(gfx0.isBlack(10 + 0, 20 + 0));
  assert(gfx0.isBlack(10 + 7, 20 + 11));

  Gfx gfx1(480, 800);
  assert(book.blitPage(gfx1, 1));
  assert(book.blitPage(gfx1, 2));
  assert(gfx1.countBlackPixels() > 40);

  // Re-render page 0 after glyph 0 was evicted -> must reload cleanly from disk.
  Gfx gfx0Again(480, 800);
  assert(book.blitPage(gfx0Again, 0));
  assert(std::memcmp(gfx0.frameBuffer(), gfx0Again.frameBuffer(),
                     static_cast<size_t>(gfx0.stride()) * static_cast<size_t>(gfx0.fbHeight())) == 0);

  book.close();
  ScratchHeap::release();
}

void testBitmapPagesAndScratchSharing() {
  TempFile tf("bitmaps.ytc");

  GlyphSpec g0{4, 4, 0, 0, {{0, 0}, {3, 3}}};
  GlyphBlockSpec blk0;
  blk0.glyphs.push_back(g0);

  std::vector<uint8_t> textStream;
  textStream.push_back(ytc::kOpStampAt);
  appendLe16(textStream, 0);
  appendLe16(textStream, 20);
  appendLe16(textStream, 30);
  textStream.push_back(ytc::kOpEnd);

  const std::vector<std::pair<int, int>> rawCropPixels = {{0, 0}, {1, 7}, {9, 12}, {15, 19}};
  const std::vector<std::pair<int, int>> deflateCropPixels = {{0, 0}, {5, 8}, {11, 23}};
  const std::vector<std::pair<int, int>> fullFramePixels = {{0, 0}, {479, 0}, {0, 799}, {479, 799}, {123, 456}};

  YtcBuilder b;
  b.width = 480;
  b.height = 800;
  b.glyphBlocks = {blk0};
  // Page 0: GlyphChunk
  b.addGlyphChunk({textStream}, false);
  // Page 1: BitmapRaw cropped (oy=16, mult of 8)
  b.addBitmapPage(ytc::PageType::BitmapRaw, 40, 16, 16, 20, rawCropPixels);
  // Page 2: BitmapDeflate cropped (oy=24)
  b.addBitmapPage(ytc::PageType::BitmapDeflate, 100, 24, 12, 24, deflateCropPixels);
  // Page 3: BitmapDelta full-frame 480x800 (borrows ScratchHeap, switches CacheMode::Glyph -> Bitmap)
  b.addBitmapPage(ytc::PageType::BitmapDelta, 0, 0, 480, 800, fullFramePixels);
  // Page 4: GlyphChunk again (re-initializes glyph cache in ScratchHeap)
  b.addGlyphChunk({textStream}, true);
  tf.writeBytes(b.build());

  assert(ScratchHeap::reserve(480, 800));
  YtcBook book;
  assert(book.open(tf.path.c_str()) == ytc::Error::Ok);
  assert(book.pageCount() == 5);

  Gfx gfx(480, 800);

  // Page 0: text
  assert(book.blitPage(gfx, 0));
  assert(gfx.countBlackPixels() == 2);
  assert(gfx.isBlack(20, 30) && gfx.isBlack(23, 33));

  // Page 1: BitmapRaw cropped
  assert(book.blitPage(gfx, 1));
  assert(gfx.countBlackPixels() == rawCropPixels.size());
  for (const auto& [px, py] : rawCropPixels) {
    assert(gfx.isBlack(40 + px, 16 + py));
  }

  // Page 2: BitmapDeflate cropped
  assert(book.blitPage(gfx, 2));
  assert(gfx.countBlackPixels() == deflateCropPixels.size());
  for (const auto& [px, py] : deflateCropPixels) {
    assert(gfx.isBlack(100 + px, 24 + py));
  }

  // Page 3: BitmapDelta full-frame 480x800
  assert(book.blitPage(gfx, 3));
  assert(gfx.countBlackPixels() == fullFramePixels.size());
  for (const auto& [px, py] : fullFramePixels) {
    assert(gfx.isBlack(px, py));
  }

  // Page 4: GlyphChunk after BitmapDelta overwrote ScratchHeap
  assert(book.blitPage(gfx, 4));
  assert(gfx.countBlackPixels() == 2);
  assert(gfx.isBlack(20, 30) && gfx.isBlack(23, 33));

  book.close();
  ScratchHeap::release();
}

void testSmallerPageCentering() {
  TempFile tf("centered.ytc");

  // 300x501 centered on 480x800 => offsetX = 90, offsetY = 149 (odd -> non-8-aligned slow path!)
  const std::vector<std::pair<int, int>> pixels = {{0, 0}, {299, 500}, {17, 23}};
  YtcBuilder b;
  b.width = 300;
  b.height = 501;
  b.addBitmapPage(ytc::PageType::BitmapRaw, 0, 0, 300, 501, pixels);
  tf.writeBytes(b.build());

  YtcBook book;
  assert(book.open(tf.path.c_str()) == ytc::Error::Ok);
  Gfx gfx(480, 800);
  assert(book.blitPage(gfx, 0));
  assert(gfx.countBlackPixels() == pixels.size());
  for (const auto& [px, py] : pixels) {
    assert(gfx.isBlack(90 + px, 149 + py));
  }
}

void testChaptersPrefetchDrawPageAndErrors() {
  TempFile tf("chapters.ytc");

  YtcBuilder b;
  const std::string longTitle(300, 'A');
  b.chapters.push_back({0, 1, "Chapter 1"});
  b.chapters.push_back({1, 2, longTitle});
  b.chapters.push_back({2, 2, "Chapter 3"});
  b.addGlyphChunk({{ytc::kOpEnd}, {ytc::kOpEnd}}, false);
  b.addBitmapPage(ytc::PageType::BitmapRaw, 0, 0, 8, 8, {{0, 0}, {7, 7}});
  tf.writeBytes(b.build());

  YtcBook book;
  assert(book.open(tf.path.c_str()) == ytc::Error::Ok);
  const auto& chs = book.getChapters();
  assert(!book.chapterReadFailed());
  assert(chs.size() == 3);
  assert(chs[0].name == "Chapter 1");
  assert(chs[0].startPage == 0);
  assert(chs[0].ready);
  assert(chs[1].name.size() == 255);
  assert(chs[1].startPage == 1);
  assert(chs[2].name == "Chapter 3");
  assert(chs[2].startPage == 2);

  // Prefetch text page into dedicated RenderedFrame pageBuffer, then blit it and
  // verify it matches direct rendering pixel-for-pixel.
  book.prefetchPage(1, 480, 800);
  {
    Gfx prefetchedGfx(480, 800);
    assert(book.blitPage(prefetchedGfx, 1));
    assert(prefetchedGfx.countBlackPixels() == 0);
  }

  // Prefetch bitmap page and out-of-range no-op
  book.prefetchPage(2, 480, 800);
  book.prefetchPage(99, 480, 800);

  // drawPage refresh cadence + prefetched bitmap page render
  Gfx gfx(480, 800);
  int pagesUntilFull = 2;
  assert(book.drawPage(gfx, 2, pagesUntilFull, 5));
  assert(gfx.presentCount == 1);
  assert(gfx.lastRefreshMode == HalDisplay::FAST_REFRESH);
  assert(pagesUntilFull == 1);
  assert(gfx.countBlackPixels() == 2);
  assert(gfx.isBlack(0, 0) && gfx.isBlack(7, 7));

  assert(book.drawPage(gfx, 0, pagesUntilFull, 5));
  assert(gfx.presentCount == 2);
  assert(gfx.lastRefreshMode == HalDisplay::HALF_REFRESH);
  assert(pagesUntilFull == 5);

  // Out of range
  assert(!book.blitPage(gfx, 3));
  assert(book.lastErrorCode() == ytc::Error::PageOutOfRange);
}

}  // namespace

int main() {
  std::printf("Running YtcBook tests...\n");
  RUN_TEST(testHasExt);
  RUN_TEST(testHeaderValidation);
  RUN_TEST(testGlyphOpcodesAndOrientation);
  RUN_TEST(testGlyphBlockDeltaAndLruEviction);
  RUN_TEST(testBitmapPagesAndScratchSharing);
  RUN_TEST(testSmallerPageCentering);
  RUN_TEST(testChaptersPrefetchDrawPageAndErrors);
  std::printf("All %d YtcBook tests passed!\n", gTestsRun);
  return 0;
}
