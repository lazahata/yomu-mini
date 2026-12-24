#pragma once

#include <cstddef>
#include <cstdint>

// YTC v1 on-disk layout (little-endian, single self-contained book file).
//
// Design:
//   - Embedded per-book glyph dictionary stored as small DEFLATE/raw blocks of
//     pre-transposed 1-bit ink masks (column-major in portrait coordinates:
//     column c runs down y, MSB = top pixel, 1 = black ink).
//   - Text pages stored as cursor-based stamp command streams grouped into
//     DEFLATE/raw chunks (<= 8 KB uncompressed) so 16+ pages share one chunk.
//   - Image pages stored as cropped, pre-transposed 1-bit bitmaps (raw,
//     DEFLATE, or column-XOR delta + DEFLATE; 0 = black, 1 = white).

namespace ytc {

constexpr uint32_t YTC_MAGIC = 0x00435459;  // "YTC\0"
constexpr uint8_t YTC_VERSION_MAJOR = 1;
constexpr uint8_t YTC_VERSION_MINOR = 0;

constexpr uint16_t kHeaderFlagRtl = 1u << 0;

constexpr uint32_t kMaxPages = 1000000u;
constexpr uint16_t kMaxChapters = 512u;
constexpr uint8_t kMaxGlyphBlockSize = 64u;
constexpr size_t kMaxPageChunkRaw = 8192u;
constexpr size_t kMaxGlyphBlockRaw = 8192u;

// GlyphBlockEntry::rawSizeAndFlags bit layout:
//   bit 15: 1 = uncompressed, 0 = raw DEFLATE
//   bit 14: 1 = column-XOR delta per glyph, 0 = plain ink mask
//   bits 0..13: uncompressed byte size (<= kMaxGlyphBlockRaw)
constexpr uint16_t kGlyphBlockFlagRaw = 0x8000u;
constexpr uint16_t kGlyphBlockFlagDelta = 0x4000u;
constexpr uint16_t kGlyphBlockSizeMask = 0x3FFFu;

// ChunkHeader::flags bit layout:
constexpr uint8_t kChunkFlagDeflate = 1u << 0;

enum class PageType : uint8_t {
  GlyphChunk = 0,     // Multi-page glyph command stream chunk
  BitmapRaw = 1,      // Cropped pre-transposed 1-bit bitmap (raw)
  BitmapDeflate = 2,  // Cropped pre-transposed 1-bit bitmap (DEFLATE)
  BitmapDelta = 3,    // Cropped pre-transposed 1-bit bitmap (column-XOR + DEFLATE)
};

// Glyph-stream control opcodes (0x00..0x7F = 1-byte glyphId stamp,
// 0x80..0xBF = 2-byte 14-bit glyphId stamp, 0xC0..0xFF = control):
constexpr uint8_t kOpEnd = 0xC0;
constexpr uint8_t kOpSetXY = 0xC1;         // u16 x, u16 y
constexpr uint8_t kOpSetStep = 0xC2;       // i16 stepX, i16 stepY
constexpr uint8_t kOpMoveRel = 0xC3;       // i8 dx, i8 dy
constexpr uint8_t kOpMoveRel16 = 0xC4;     // i16 dx, i16 dy
constexpr uint8_t kOpStampU16 = 0xC5;      // u16 glyphId (auto-advance)
constexpr uint8_t kOpStampAt = 0xC6;       // u16 glyphId, u16 x, u16 y (no cursor move)
constexpr uint8_t kOpStampAdvX = 0xC7;     // u16 glyphId, i8 advX
constexpr uint8_t kOpStampAdvY = 0xC8;     // u16 glyphId, i8 advY
constexpr uint8_t kOpFillRect = 0xC9;      // u16 x, u16 y, u16 w, u16 h, u8 color (0=black, 1=white)
constexpr uint8_t kOpInlineBitmap = 0xCA;  // u16 ox, u16 oy (mult of 8), u16 w, u16 h + w*((h+7)/8) ink bytes

#pragma pack(push, 1)
struct Header {
  uint32_t magic;
  uint8_t versionMajor;
  uint8_t versionMinor;
  uint16_t flags;
  uint16_t width;
  uint16_t height;
  uint32_t pageCount;
  uint16_t chapterCount;
  uint16_t glyphCount;
  uint16_t glyphBlockCount;
  uint8_t glyphBlockSize;
  uint8_t reserved0;
  uint16_t titleLen;
  uint16_t reserved1;
  uint32_t glyphBlockTableOffset;
  uint32_t pageTableOffset;
  uint32_t chapterOffset;
  uint32_t dataOffset;
  uint32_t reserved2;
};

// 8-byte page table entry.
//   Bitmap*:    meta = (type << 28) | payloadSize (28 bits)
//   GlyphChunk: meta = (0 << 28) | (subIndex << 20) | chunkDiskSize (20 bits)
struct PageTableEntry {
  uint32_t offset;
  uint32_t meta;
};

struct GlyphBlockEntry {
  uint32_t offset;
  uint16_t diskSize;
  uint16_t rawSizeAndFlags;
};

struct GlyphHeader {
  uint8_t width;
  uint8_t height;
  int8_t xOffset;
  int8_t yOffset;
};

struct ChunkHeader {
  uint16_t rawSize;
  uint8_t flags;
  uint8_t reserved;
};

struct BitmapRect {
  uint16_t ox;
  uint16_t oy;  // must be a multiple of 8
  uint16_t w;
  uint16_t h;
};

struct ChapterHeader {
  uint32_t startPage;  // 0-based, inclusive
  uint32_t endPage;    // 0-based, inclusive
  uint16_t nameLen;    // UTF-8 byte count immediately following
};
#pragma pack(pop)

struct PageInfo {
  uint32_t offset;
  uint32_t size;
  uint8_t subIndex;
  PageType type;
};

enum class Error : uint8_t {
  Ok = 0,
  FileNotFound,
  InvalidMagic,
  InvalidVersion,
  CorruptedHeader,
  PageOutOfRange,
  ReadError,
  TooLarge,
  OutOfMemory,
  DecodeFailed,
};

inline const char* errorName(Error err) {
  switch (err) {
    case Error::Ok:
      return "OK";
    case Error::FileNotFound:
      return "file not found";
    case Error::InvalidMagic:
      return "invalid magic";
    case Error::InvalidVersion:
      return "unsupported version";
    case Error::CorruptedHeader:
      return "corrupted header";
    case Error::PageOutOfRange:
      return "page out of range";
    case Error::ReadError:
      return "read error";
    case Error::TooLarge:
      return "page larger than screen";
    case Error::OutOfMemory:
      return "out of memory";
    case Error::DecodeFailed:
      return "page decompression failed";
    default:
      return "unknown";
  }
}

}  // namespace ytc
