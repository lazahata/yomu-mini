#include "PicturePage.h"

#include "PictureDither.h"

#include <HalTime.h>
#include <Logging.h>

#include <esp_heap_caps.h>
#include <pngle.h>
#include <tjpgd.h>

#include <cstdlib>
#include <cstring>

namespace ts {
namespace {

constexpr uint32_t kBandRows = 16;
constexpr uint16_t kMaxJpegWidth = 3072;  // 16-row band stays within 48 KB
constexpr uint16_t kMaxPngWidth = 8192;

struct Heap {
  void* p[12]{};
  int n = 0;
  void* take(const size_t bytes) {
    if (bytes == 0 || n >= 12) {
      return nullptr;
    }
    void* b = malloc(bytes);
    if (b) {
      p[n++] = b;
    }
    return b;
  }
  ~Heap() {
    for (int i = 0; i < n; ++i) {
      free(p[i]);
    }
  }
};

struct PsramBuf {
  uint8_t* ptr = nullptr;
  bool alloc(const size_t bytes) {
    reset();
    if (bytes == 0) {
      return false;
    }
    // Temporary fitted grayscale frame (<= 384 KB) lives in PSRAM so internal DRAM stays clear.
    ptr = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    return ptr != nullptr;
  }
  void reset() {
    if (ptr) {
      heap_caps_free(ptr);
      ptr = nullptr;
    }
  }
  ~PsramBuf() { reset(); }
};

// Parse JPEG APP1/Exif TIFF Orientation tag (0x0112). Returns 1..8 (1 = normal).
uint8_t jpegExifOrientation(HalFile& image) {
  uint8_t orient = 1;
  uint8_t mag[2]{};
  if (!image.seekSet(0) || image.read(mag, 2) != 2 || mag[0] != 0xFF || mag[1] != 0xD8) {
    image.seekSet(0);
    return 1;
  }
  for (int step = 0; step < 64; ++step) {
    uint8_t one = 0;
    if (image.read(&one, 1) != 1 || one != 0xFF) {
      break;
    }
    do {
      if (image.read(&one, 1) != 1) {
        one = 0;
        break;
      }
    } while (one == 0xFF);
    const uint8_t marker = one;
    if (marker == 0 || marker == 0xD9 || marker == 0xDA) {
      break;
    }
    if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
      continue;
    }
    uint8_t lb[2]{};
    if (image.read(lb, 2) != 2) {
      break;
    }
    const uint32_t segLen = (static_cast<uint32_t>(lb[0]) << 8) | lb[1];
    if (segLen < 2) {
      break;
    }
    const uint32_t payload = segLen - 2;
    if (marker == 0xE1 && payload >= 14) {
      const uint32_t readN = payload < 1024u ? payload : 1024u;
      uint8_t buf[1024];
      if (image.read(buf, readN) == static_cast<int>(readN) && memcmp(buf, "Exif\0\0", 6) == 0) {
        const uint8_t* tiff = buf + 6;
        const uint32_t tiffLen = readN - 6;
        if (tiffLen >= 8 && ((tiff[0] == 'I' && tiff[1] == 'I') || (tiff[0] == 'M' && tiff[1] == 'M'))) {
          const bool le = tiff[0] == 'I';
          auto r16 = [&](const uint32_t off) -> uint16_t {
            return le ? static_cast<uint16_t>(tiff[off] | (tiff[off + 1] << 8))
                      : static_cast<uint16_t>((tiff[off] << 8) | tiff[off + 1]);
          };
          auto r32 = [&](const uint32_t off) -> uint32_t {
            return le ? (static_cast<uint32_t>(tiff[off]) | (static_cast<uint32_t>(tiff[off + 1]) << 8) |
                         (static_cast<uint32_t>(tiff[off + 2]) << 16) | (static_cast<uint32_t>(tiff[off + 3]) << 24))
                      : ((static_cast<uint32_t>(tiff[off]) << 24) | (static_cast<uint32_t>(tiff[off + 1]) << 16) |
                         (static_cast<uint32_t>(tiff[off + 2]) << 8) | static_cast<uint32_t>(tiff[off + 3]));
          };
          const uint32_t ifd = r32(4);
          if (ifd <= tiffLen && tiffLen - ifd >= 2u) {
            const uint16_t entries = r16(ifd);
            const uint32_t avail = tiffLen - ifd - 2u;
            for (uint16_t i = 0; i < entries; ++i) {
              const uint32_t entOff = static_cast<uint32_t>(i) * 12u;
              if (entOff > avail || avail - entOff < 12u) {
                break;
              }
              const uint32_t e = ifd + 2u + entOff;
              if (r16(e) == 0x0112u && r16(e + 2) == 3u && r32(e + 4) == 1u) {
                const uint16_t v = r16(e + 8);
                if (v >= 1 && v <= 8) {
                  orient = static_cast<uint8_t>(v);
                }
                break;
              }
            }
          }
        }
        break;
      }
      if (payload > readN && !image.seekCur(static_cast<int64_t>(payload - readN))) {
        break;
      }
      continue;
    }
    if (!image.seekCur(static_cast<int64_t>(payload))) {
      break;
    }
  }
  image.seekSet(0);
  return orient;
}

struct PageSink {
  HalFile* file = nullptr;
  uint16_t rowBytes = 0;
  uint16_t offX = 0;
  uint16_t fitY = 0;
  uint16_t fitW = 0;
  uint16_t fitH = 0;
  int16_t* errCur = nullptr;
  int16_t* errNext = nullptr;
  uint8_t* packed = nullptr;
  uint8_t* zeros = nullptr;
  uint8_t* grayBuf = nullptr;  // optional PSRAM fitted gray frame for line-art vs photo decision
  uint16_t rows = 0;
  bool ok = true;
};

struct RowScaler {
  uint16_t srcW = 0;
  uint16_t srcH = 0;
  uint16_t dstW = 0;
  uint16_t dstH = 0;
  uint8_t* dstRow = nullptr;
  uint32_t* sums = nullptr;
  uint16_t* counts = nullptr;
  PageSink* sink = nullptr;
  uint32_t nextDst = 0;
  bool stopped = false;

  void resetAccum() {
    memset(sums, 0, static_cast<size_t>(dstW) * sizeof(uint32_t));
    memset(counts, 0, static_cast<size_t>(dstW) * sizeof(uint16_t));
  }

  bool emitAveraged() {
    for (uint32_t x = 0; x < dstW; ++x) {
      dstRow[x] = counts[x] != 0 ? static_cast<uint8_t>(sums[x] / counts[x]) : 0xFF;
    }
    if (!sink->ok) {
      stopped = true;
      return false;
    }
    if ((sink->rows & 15) == 0) {
      yield();
    }
    if (sink->grayBuf) {
      memcpy(sink->grayBuf + static_cast<size_t>(sink->rows) * dstW, dstRow, dstW);
    } else {
      memset(sink->packed, 0, sink->rowBytes);
      ditherRow(dstRow, dstW, sink->errCur, sink->errNext, sink->packed, sink->offX);
      if (sink->file->write(sink->packed, sink->rowBytes) != sink->rowBytes) {
        sink->ok = false;
        stopped = true;
        return false;
      }
    }
    ++sink->rows;
    ++nextDst;
    resetAccum();
    return true;
  }

  bool feedSourceRow(const uint32_t srcY, const uint8_t* gray) {
    if ((srcY & 0x1Fu) == 0) {
      feedLoopWDT();
    }
    while (nextDst < dstH && srcY >= static_cast<uint64_t>(nextDst + 1) * srcH / dstH) {
      if (!emitAveraged()) {
        return false;
      }
    }
    if (nextDst >= dstH || !gray) {
      return true;
    }
    for (uint32_t x = 0; x < srcW; ++x) {
      const uint32_t dx = static_cast<uint64_t>(x) * dstW / srcW;
      sums[dx] += gray[x];
      ++counts[dx];
    }
    if (srcY + 1 == srcH) {
      while (nextDst < dstH) {
        if (!emitAveraged()) {
          return false;
        }
      }
    }
    return true;
  }
};

bool allocScaler(RowScaler& scaler, Heap& heap) {
  scaler.dstRow = static_cast<uint8_t*>(heap.take(scaler.dstW));
  scaler.sums = static_cast<uint32_t*>(heap.take(static_cast<size_t>(scaler.dstW) * sizeof(uint32_t)));
  scaler.counts = static_cast<uint16_t*>(heap.take(static_cast<size_t>(scaler.dstW) * sizeof(uint16_t)));
  if (!scaler.dstRow || !scaler.sums || !scaler.counts) {
    return false;
  }
  scaler.resetAccum();
  return true;
}

// `packed` and `zeros` are already allocated (one page row each).
bool allocSink(PageSink& sink, Heap& heap, const uint16_t fitW) {
  sink.errCur = static_cast<int16_t*>(heap.take(static_cast<size_t>(fitW) * sizeof(int16_t)));
  sink.errNext = static_cast<int16_t*>(heap.take(static_cast<size_t>(fitW) * sizeof(int16_t)));
  if (!sink.errCur || !sink.errNext || !sink.packed || !sink.zeros) {
    return false;
  }
  memset(sink.errCur, 0, static_cast<size_t>(fitW) * sizeof(int16_t));
  return true;
}

bool writeZeros(HalFile& file, uint8_t* zeros, const uint16_t rowBytes, const uint16_t nrows) {
  for (uint16_t i = 0; i < nrows; ++i) {
    if (file.write(zeros, rowBytes) != rowBytes) {
      return false;
    }
  }
  return true;
}

// Binarize a buffered fitted grayscale frame to the 1-bit page file, picking
// crisp coverage cut for line art and white-margin-safe Floyd–Steinberg for photos.
bool flushGrayFrame(PageSink& sink, const uint16_t pageH) {
  if (!sink.grayBuf || !sink.file || sink.fitW == 0 || sink.fitH == 0) {
    return false;
  }
  const bool lineArt = isLineArtImage(sink.grayBuf, static_cast<size_t>(sink.fitW) * sink.fitH);
  if (!writeZeros(*sink.file, sink.zeros, sink.rowBytes, sink.fitY)) {
    return false;
  }
  if (!lineArt) {
    memset(sink.errCur, 0, static_cast<size_t>(sink.fitW) * sizeof(int16_t));
  }
  for (uint16_t y = 0; y < sink.fitH; ++y) {
    if ((y & 15) == 0) {
      yield();
    }
    memset(sink.packed, 0, sink.rowBytes);
    const uint8_t* row = sink.grayBuf + static_cast<size_t>(y) * sink.fitW;
    if (lineArt) {
      cutRow(row, sink.fitW, sink.packed, sink.offX);
    } else {
      ditherRow(row, sink.fitW, sink.errCur, sink.errNext, sink.packed, sink.offX);
    }
    if (sink.file->write(sink.packed, sink.rowBytes) != sink.rowBytes) {
      return false;
    }
  }
  const uint16_t bottom = static_cast<uint16_t>(pageH - sink.fitY - sink.fitH);
  return writeZeros(*sink.file, sink.zeros, sink.rowBytes, bottom);
}

struct JpegDec {
  HalFile* file = nullptr;
  uint8_t* skip = nullptr;
  bool ioError = false;
  RowScaler scaler;
  uint8_t* band = nullptr;
  uint16_t bandW = 0;
  uint32_t bandTop = 0;
  uint32_t bandFilled = 0;
  // Oriented accumulation path when EXIF orientation != 1.
  uint8_t orient = 1;
  uint16_t rawW = 0;
  uint16_t rawH = 0;
  uint16_t oriW = 0;
  uint16_t oriH = 0;
  uint16_t dstW = 0;
  uint16_t dstH = 0;
  uint16_t* oriSums = nullptr;
  uint8_t* oriCounts = nullptr;

  void flush(const uint32_t upTo) {
    while (bandTop < upTo && !scaler.stopped) {
      scaler.feedSourceRow(bandTop, band + static_cast<size_t>(bandTop % kBandRows) * bandW);
      ++bandTop;
    }
  }
};

size_t jpegInput(JDEC* jd, uint8_t* buf, const size_t len) {
  auto* dec = static_cast<JpegDec*>(jd->device);
  size_t total = 0;
  while (total < len) {
    uint8_t* dst = buf != nullptr ? buf + total : dec->skip;
    const size_t want = buf != nullptr ? len - total : (len - total < 1024 ? len - total : 1024);
    const int n = dec->file->read(dst, want);
    if (n < 0) {
      dec->ioError = true;
      return 0;
    }
    if (n == 0) {
      break;
    }
    total += static_cast<size_t>(n);
  }
  return total;
}

int jpegOutput(JDEC* jd, void* bitmap, JRECT* rect) {
  auto* dec = static_cast<JpegDec*>(jd->device);
  if (dec->oriSums && dec->oriCounts) {
    if (rect->left == 0) {
      feedLoopWDT();
    }
    const auto* src = static_cast<const uint8_t*>(bitmap);
    const uint16_t rw = static_cast<uint16_t>(rect->right - rect->left + 1);
    for (uint16_t y = rect->top; y <= rect->bottom; ++y) {
      for (uint16_t x = rect->left; x <= rect->right; ++x) {
        const uint8_t v = src[static_cast<size_t>(y - rect->top) * rw + (x - rect->left)];
        uint32_t ox = x;
        uint32_t oy = y;
        switch (dec->orient) {
          case 2:
            ox = dec->rawW - 1u - x;
            break;
          case 3:
            ox = dec->rawW - 1u - x;
            oy = dec->rawH - 1u - y;
            break;
          case 4:
            oy = dec->rawH - 1u - y;
            break;
          case 5:
            ox = y;
            oy = x;
            break;
          case 6:
            ox = dec->rawH - 1u - y;
            oy = x;
            break;
          case 7:
            ox = dec->rawH - 1u - y;
            oy = dec->rawW - 1u - x;
            break;
          case 8:
            ox = y;
            oy = dec->rawW - 1u - x;
            break;
          default:
            break;
        }
        const uint32_t dx = static_cast<uint64_t>(ox) * dec->dstW / dec->oriW;
        const uint32_t dy = static_cast<uint64_t>(oy) * dec->dstH / dec->oriH;
        const size_t idx = static_cast<size_t>(dy) * dec->dstW + dx;
        if (dec->oriCounts[idx] < 255) {
          dec->oriSums[idx] = static_cast<uint16_t>(dec->oriSums[idx] + v);
          ++dec->oriCounts[idx];
        }
      }
    }
    return 1;
  }
  if (dec->scaler.stopped) {
    return 0;
  }
  if (static_cast<uint32_t>(rect->top) >= dec->bandFilled) {
    dec->flush(dec->bandFilled);
    dec->bandFilled = static_cast<uint32_t>(rect->bottom) + 1;
  }
  const auto* src = static_cast<const uint8_t*>(bitmap);
  const uint16_t rw = static_cast<uint16_t>(rect->right - rect->left + 1);
  for (uint16_t y = rect->top; y <= rect->bottom; ++y) {
    memcpy(dec->band + (static_cast<size_t>(y % kBandRows) * dec->bandW) + rect->left, src, rw);
    src += rw;
  }
  return 1;
}

uint8_t rgbaToGray(const uint8_t rgba[4]) {
  const int gray = (rgba[0] * 299 + rgba[1] * 587 + rgba[2] * 114) / 1000;
  return static_cast<uint8_t>(255 - ((255 - gray) * rgba[3]) / 255);
}

struct PngDec {
  Heap* heap = nullptr;
  PageSink* sink = nullptr;
  PsramBuf* grayHold = nullptr;
  RowScaler scaler;
  uint8_t* srcRow = nullptr;
  uint16_t pageW = 0;
  uint16_t pageH = 0;
  uint32_t currentY = 0;
  bool rowOpen = false;
  bool unsupported = false;
  bool failed = false;
  bool ready = false;
};

void pngDraw(pngle_t* png, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t rgba[4]) {
  auto* dec = static_cast<PngDec*>(pngle_get_user_data(png));
  if (!dec || dec->unsupported || dec->failed || !dec->ready || dec->scaler.stopped) {
    return;
  }
  const uint8_t gray = rgbaToGray(rgba);
  for (uint32_t yy = y; yy < y + h; ++yy) {
    if (yy != dec->currentY || !dec->rowOpen) {
      if (dec->rowOpen && yy < dec->currentY) {
        dec->failed = true;
        return;
      }
      if (dec->rowOpen && !dec->scaler.feedSourceRow(dec->currentY, dec->srcRow)) {
        return;
      }
      const uint32_t gap0 = dec->rowOpen ? dec->currentY + 1 : 0;
      for (uint32_t gap = gap0; gap < yy; ++gap) {
        memset(dec->srcRow, 0xFF, dec->scaler.srcW);
        if (!dec->scaler.feedSourceRow(gap, dec->srcRow)) {
          return;
        }
      }
      memset(dec->srcRow, 0xFF, dec->scaler.srcW);
      dec->currentY = yy;
    }
    for (uint32_t xx = x; xx < x + w && xx < dec->scaler.srcW; ++xx) {
      dec->srcRow[xx] = gray;
    }
    dec->rowOpen = true;
  }
}

void pngOnInit(pngle_t* png, uint32_t w, uint32_t h) {
  auto* dec = static_cast<PngDec*>(pngle_get_user_data(png));
  const pngle_ihdr_t* ihdr = pngle_get_ihdr(png);
  if (!dec || !ihdr || ihdr->interlace != 0) {
    if (dec) {
      dec->unsupported = true;
    }
    return;
  }
  if (w == 0 || h == 0 || w > kMaxPngWidth || h > 65535) {
    dec->failed = true;
    return;
  }
  const FitBox fit = containFit(static_cast<uint16_t>(w), static_cast<uint16_t>(h), dec->pageW, dec->pageH);
  if (fit.w == 0 || fit.h == 0 || !allocSink(*dec->sink, *dec->heap, fit.w)) {
    dec->failed = true;
    return;
  }
  dec->sink->offX = fit.x;
  dec->sink->fitY = fit.y;
  dec->sink->fitW = fit.w;
  dec->sink->fitH = fit.h;
  if (dec->grayHold && dec->grayHold->alloc(static_cast<size_t>(fit.w) * fit.h)) {
    dec->sink->grayBuf = dec->grayHold->ptr;
  }
  dec->scaler.srcW = static_cast<uint16_t>(w);
  dec->scaler.srcH = static_cast<uint16_t>(h);
  dec->scaler.dstW = fit.w;
  dec->scaler.dstH = fit.h;
  dec->scaler.sink = dec->sink;
  dec->srcRow = static_cast<uint8_t*>(dec->heap->take(w));
  if (!dec->srcRow || !allocScaler(dec->scaler, *dec->heap)) {
    dec->failed = true;
    return;
  }
  memset(dec->srcRow, 0xFF, w);
  if (!dec->sink->grayBuf && !writeZeros(*dec->sink->file, dec->sink->zeros, dec->sink->rowBytes, fit.y)) {
    dec->failed = true;
    return;
  }
  dec->ready = true;
}

struct PngHold {
  pngle_t* p = nullptr;
  ~PngHold() {
    if (p) {
      pngle_destroy(p);
    }
  }
};

}  // namespace

bool imagePixelSize(HalFile& image, uint16_t& w, uint16_t& h) {
  w = 0;
  h = 0;
  uint8_t mag[8]{};
  if (!image.seekSet(0) || image.read(mag, sizeof(mag)) != static_cast<int>(sizeof(mag))) {
    image.seekSet(0);
    return false;
  }
  const bool png = mag[0] == 0x89 && mag[1] == 'P' && mag[2] == 'N' && mag[3] == 'G';
  const bool jpeg = mag[0] == 0xFF && mag[1] == 0xD8;
  bool ok = false;
  if (png) {
    uint8_t dim[8]{};
    if (image.seekSet(16) && image.read(dim, sizeof(dim)) == static_cast<int>(sizeof(dim))) {
      const uint32_t W = (static_cast<uint32_t>(dim[0]) << 24) | (static_cast<uint32_t>(dim[1]) << 16) |
                         (static_cast<uint32_t>(dim[2]) << 8) | dim[3];
      const uint32_t H = (static_cast<uint32_t>(dim[4]) << 24) | (static_cast<uint32_t>(dim[5]) << 16) |
                         (static_cast<uint32_t>(dim[6]) << 8) | dim[7];
      if (W > 0 && H > 0 && W <= 65535u && H <= 65535u) {
        w = static_cast<uint16_t>(W);
        h = static_cast<uint16_t>(H);
        ok = true;
      }
    }
  } else if (jpeg && image.seekSet(2)) {
    for (int step = 0; step < 80 && !ok; ++step) {
      uint8_t one = 0;
      if (image.read(&one, 1) != 1 || one != 0xFF) {
        break;
      }
      do {
        if (image.read(&one, 1) != 1) {
          one = 0;
          break;
        }
      } while (one == 0xFF);
      const uint8_t marker = one;
      if (marker == 0 || marker == 0xD9 || marker == 0xDA) {
        break;
      }
      if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
        continue;
      }
      uint8_t lb[2]{};
      if (image.read(lb, 2) != 2) {
        break;
      }
      const int len = (static_cast<int>(lb[0]) << 8) | lb[1];
      if (len < 2) {
        break;
      }
      const bool sof = marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
      if (sof) {
        uint8_t sofBuf[5]{};
        if (image.read(sofBuf, sizeof(sofBuf)) == static_cast<int>(sizeof(sofBuf))) {
          const uint32_t H = (static_cast<uint32_t>(sofBuf[1]) << 8) | sofBuf[2];
          const uint32_t W = (static_cast<uint32_t>(sofBuf[3]) << 8) | sofBuf[4];
          if (W > 0 && H > 0 && W <= 65535u && H <= 65535u) {
            w = static_cast<uint16_t>(W);
            h = static_cast<uint16_t>(H);
            ok = true;
          }
        }
        break;
      }
      if (!image.seekCur(len - 2)) {
        break;
      }
    }
    if (ok && jpegExifOrientation(image) >= 5) {
      const uint16_t tmp = w;
      w = h;
      h = tmp;
    }
  }
  image.seekSet(0);
  return ok;
}

bool PictureWriter::begin(const char* path, const uint16_t w, const uint16_t h, const bool append) {
  end();
  if (!path || w == 0 || h == 0) {
    return false;
  }
  pageW = w;
  pageH = h;
  rowBytes = static_cast<uint16_t>(pictureRowBytes(w));
  pageBytes = static_cast<uint32_t>(rowBytes) * h;
  slotBytes = kPictureSlotMeta + pageBytes;
  n = 0;
  if (append) {
    HalFile probe;
    uint8_t hdr[10];
    if (Storage.openFileForRead("PIC", path, probe) && probe.read(hdr, sizeof(hdr)) == static_cast<int>(sizeof(hdr))) {
      const uint32_t magic = static_cast<uint32_t>(hdr[0]) | (static_cast<uint32_t>(hdr[1]) << 8) |
                             (static_cast<uint32_t>(hdr[2]) << 16) | (static_cast<uint32_t>(hdr[3]) << 24);
      const uint16_t count = static_cast<uint16_t>(hdr[4] | (hdr[5] << 8));
      const uint16_t pw = static_cast<uint16_t>(hdr[6] | (hdr[7] << 8));
      const uint16_t ph = static_cast<uint16_t>(hdr[8] | (hdr[9] << 8));
      const uint64_t fsz = probe.fileSize();
      probe.close();
      const uint64_t needBytes = static_cast<uint64_t>(kPictureHeader) + static_cast<uint64_t>(count) * slotBytes;
      if (magic == kPictureMagic && pw == w && ph == h && count <= kMaxPictures && fsz >= needBytes) {
        out = Storage.open(path, O_RDWR);
        if (out) {
          n = count;
          return true;
        }
      }
    }
  }
  if (!Storage.openFileForWrite("PIC", path, out)) {
    pageW = 0;
    return false;
  }
  const uint32_t magic = kPictureMagic;
  const uint16_t zero = 0;
  const uint32_t pad = 0;
  if (out.write(&magic, 4) != 4 || out.write(&n, 2) != 2 || out.write(&pageW, 2) != 2 || out.write(&pageH, 2) != 2 ||
      out.write(&zero, 2) != 2 || out.write(&pad, 4) != 4) {
    end();
    return false;
  }
  return true;
}

void PictureWriter::end() {
  if (out.isOpen()) {
    out.close();
  }
  pageW = 0;
  pageH = 0;
  n = 0;
  rowBytes = 0;
  pageBytes = 0;
  slotBytes = 0;
}

bool PictureWriter::seekSlot() {
  const uint64_t slotOff = static_cast<uint64_t>(kPictureHeader) + static_cast<uint64_t>(n) * slotBytes;
  if (slotOff + slotBytes > 0xFFFFFFFFull) {
    return false;
  }
  const uint8_t zeroDims[kPictureSlotMeta]{};
  return out.seekSet(static_cast<size_t>(slotOff)) &&
         out.write(zeroDims, sizeof zeroDims) == static_cast<int>(sizeof zeroDims);
}

bool PictureWriter::writeZeroRows(uint8_t* zeros, const uint16_t nrows) {
  return writeZeros(out, zeros, rowBytes, nrows);
}

uint16_t PictureWriter::commit(const uint16_t srcW, const uint16_t srcH) {
  if (n >= kMaxPictures || srcW == 0 || srcH == 0) {
    return 0;
  }
  const uint16_t id = static_cast<uint16_t>(n + 1);
  const uint64_t slotOff = static_cast<uint64_t>(kPictureHeader) + static_cast<uint64_t>(id - 1) * slotBytes;
  if (slotOff + slotBytes > 0xFFFFFFFFull) {
    return 0;
  }
  const uint16_t dims[2] = {srcW, srcH};
  if (!out.seekSet(static_cast<size_t>(slotOff)) || out.write(dims, sizeof dims) != static_cast<int>(sizeof dims) ||
      !out.seekSet(4) || out.write(&id, 2) != 2) {
    return 0;
  }
  n = id;
  return id;
}

uint16_t PictureWriter::addJpeg(HalFile& image) {
  if (!ready() || n >= kMaxPictures) {
    return 0;
  }
  const uint8_t orient = jpegExifOrientation(image);
  Heap heap;
  auto* work = static_cast<uint8_t*>(heap.take(8 * 1024));
  auto* skip = static_cast<uint8_t*>(heap.take(1024));
  if (!work || !skip || !image.seekSet(0)) {
    return 0;
  }
  JpegDec dec;
  dec.file = &image;
  dec.skip = skip;
  dec.orient = orient;
  JDEC jd;
  const JRESULT prep = jd_prepare(&jd, jpegInput, work, 8 * 1024, &dec);
  if (prep != JDR_OK) {
    LOG_INF("PIC", "jpeg prepare %d", static_cast<int>(prep));
    return 0;
  }
  const bool swapped = orient >= 5;
  const uint16_t checkW = swapped ? pageH : pageW;
  const uint16_t checkH = swapped ? pageW : pageH;
  uint8_t scale = 0;
  while (scale < 3 && (jd.width >> (scale + 1)) >= checkW && (jd.height >> (scale + 1)) >= checkH) {
    ++scale;
  }
  const uint16_t srcW = static_cast<uint16_t>(jd.width >> scale);
  const uint16_t srcH = static_cast<uint16_t>(jd.height >> scale);
  if (srcW == 0 || srcH == 0 || srcW > kMaxJpegWidth) {
    LOG_INF("PIC", "jpeg skip %ux%u scale %u", jd.width, jd.height, scale);
    return 0;
  }
  const uint16_t oriW = swapped ? srcH : srcW;
  const uint16_t oriH = swapped ? srcW : srcH;
  FitBox fit = containFit(oriW, oriH, pageW, pageH);
  if (fit.w == 0 || fit.h == 0) {
    return 0;
  }
  PageSink sink;
  sink.file = &out;
  sink.rowBytes = rowBytes;
  sink.offX = fit.x;
  sink.fitY = fit.y;
  sink.fitW = fit.w;
  sink.fitH = fit.h;
  sink.packed = static_cast<uint8_t*>(heap.take(rowBytes));
  sink.zeros = static_cast<uint8_t*>(heap.take(rowBytes));
  if (!sink.packed || !sink.zeros) {
    return 0;
  }
  memset(sink.zeros, 0, rowBytes);

  PsramBuf grayHold;
  size_t pixels = static_cast<size_t>(fit.w) * fit.h;
  if (orient != 1) {
    PsramBuf sumHold;
    PsramBuf cntHold;
    if (sumHold.alloc(pixels * sizeof(uint16_t)) && cntHold.alloc(pixels)) {
      memset(sumHold.ptr, 0, pixels * sizeof(uint16_t));
      memset(cntHold.ptr, 0, pixels);
      dec.rawW = srcW;
      dec.rawH = srcH;
      dec.oriW = oriW;
      dec.oriH = oriH;
      dec.dstW = fit.w;
      dec.dstH = fit.h;
      dec.oriSums = reinterpret_cast<uint16_t*>(sumHold.ptr);
      dec.oriCounts = cntHold.ptr;
      const JRESULT jr = jd_decomp(&jd, jpegOutput, scale);
      if (dec.ioError || jr != JDR_OK || !grayHold.alloc(pixels) || !allocSink(sink, heap, fit.w) || !seekSlot()) {
        LOG_INF("PIC", "jpeg orient %u decode %d", orient, static_cast<int>(jr));
        return 0;
      }
      for (size_t i = 0; i < pixels; ++i) {
        grayHold.ptr[i] = dec.oriCounts[i] != 0 ? static_cast<uint8_t>(dec.oriSums[i] / dec.oriCounts[i]) : 0xFF;
      }
      sumHold.reset();
      cntHold.reset();
      sink.grayBuf = grayHold.ptr;
      if (!flushGrayFrame(sink, pageH)) {
        return 0;
      }
      return commit(oriW, oriH);
    }
    // If PSRAM was unavailable for oriented accumulation, recompute fit for unrotated streaming.
    if (swapped) {
      fit = containFit(srcW, srcH, pageW, pageH);
      if (fit.w == 0 || fit.h == 0) {
        return 0;
      }
      sink.offX = fit.x;
      sink.fitY = fit.y;
      sink.fitW = fit.w;
      sink.fitH = fit.h;
      pixels = static_cast<size_t>(fit.w) * fit.h;
    }
  }

  if (!allocSink(sink, heap, fit.w)) {
    return 0;
  }
  if (grayHold.alloc(pixels)) {
    sink.grayBuf = grayHold.ptr;
  }
  dec.scaler.srcW = srcW;
  dec.scaler.srcH = srcH;
  dec.scaler.dstW = fit.w;
  dec.scaler.dstH = fit.h;
  dec.scaler.sink = &sink;
  dec.bandW = srcW;
  dec.band = static_cast<uint8_t*>(heap.take(static_cast<size_t>(srcW) * kBandRows));
  if (!dec.band || !allocScaler(dec.scaler, heap) || !seekSlot()) {
    return 0;
  }
  if (!sink.grayBuf && !writeZeroRows(sink.zeros, fit.y)) {
    return 0;
  }
  const JRESULT jr = jd_decomp(&jd, jpegOutput, scale);
  if (!dec.scaler.stopped) {
    dec.flush(srcH);
  }
  if (dec.ioError || (jr != JDR_OK && !dec.scaler.stopped) || !sink.ok || sink.rows != fit.h) {
    LOG_INF("PIC", "jpeg decode %d rows %u/%u", static_cast<int>(jr), sink.rows, fit.h);
    return 0;
  }
  if (sink.grayBuf) {
    if (!flushGrayFrame(sink, pageH)) {
      return 0;
    }
  } else if (!writeZeroRows(sink.zeros, static_cast<uint16_t>(pageH - fit.y - fit.h))) {
    return 0;
  }
  return commit(srcW, srcH);
}

uint16_t PictureWriter::addPng(HalFile& image) {
  if (!ready() || n >= kMaxPictures) {
    return 0;
  }
  Heap heap;
  PageSink sink;
  sink.file = &out;
  sink.rowBytes = rowBytes;
  sink.packed = static_cast<uint8_t*>(heap.take(rowBytes));
  sink.zeros = static_cast<uint8_t*>(heap.take(rowBytes));
  auto* window = static_cast<uint8_t*>(heap.take(8192));
  if (!sink.packed || !sink.zeros || !window || !image.seekSet(0)) {
    return 0;
  }
  memset(sink.zeros, 0, rowBytes);
  PsramBuf grayHold;
  PngDec dec;
  dec.heap = &heap;
  dec.sink = &sink;
  dec.grayHold = &grayHold;
  dec.pageW = pageW;
  dec.pageH = pageH;
  PngHold hold;
  hold.p = pngle_new();
  if (!hold.p || !seekSlot()) {
    return 0;
  }
  pngle_set_user_data(hold.p, &dec);
  pngle_set_init_callback(hold.p, pngOnInit);
  pngle_set_draw_callback(hold.p, pngDraw);
  size_t have = 0;
  bool io = false;
  while (!dec.failed && !dec.unsupported && !dec.scaler.stopped) {
    if (have >= 8192) {
      dec.failed = true;
      break;
    }
    const int nread = image.read(window + have, 8192 - have);
    if (nread < 0) {
      io = true;
      break;
    }
    if (nread == 0) {
      break;
    }
    have += static_cast<size_t>(nread);
    const int ate = pngle_feed(hold.p, window, have);
    if (ate < 0) {
      dec.failed = true;
      break;
    }
    if (ate > 0) {
      memmove(window, window + ate, have - static_cast<size_t>(ate));
      have -= static_cast<size_t>(ate);
    }
  }
  if (dec.ready && dec.rowOpen && !dec.failed) {
    dec.scaler.feedSourceRow(dec.currentY, dec.srcRow);
  }
  if (io || dec.failed || dec.unsupported || !dec.ready || !sink.ok || sink.rows != dec.scaler.dstH) {
    LOG_INF("PIC", "png skip interlace=%d rows=%u", dec.unsupported ? 1 : 0, sink.rows);
    return 0;
  }
  if (sink.grayBuf) {
    if (!flushGrayFrame(sink, pageH)) {
      return 0;
    }
  } else {
    const uint16_t bottom = static_cast<uint16_t>(pageH - sink.fitY - dec.scaler.dstH);
    if (!writeZeroRows(sink.zeros, bottom)) {
      return 0;
    }
  }
  return commit(dec.scaler.srcW, dec.scaler.srcH);
}

bool pictureRead(const char* path, const uint16_t id, const uint16_t pageW, const uint16_t pageH, uint8_t* dst,
                 const size_t dstBytes) {
  if (!path || !dst || id == 0 || id > kMaxPictures || pageW == 0 || pageH == 0) {
    return false;
  }
  const size_t need = pictureRowBytes(pageW) * pageH;
  if (dstBytes < need) {
    return false;
  }
  HalFile f;
  if (!Storage.openFileForRead("PIC", path, f)) {
    return false;
  }
  uint8_t hdr[16];
  if (f.read(hdr, 16) != 16) {
    return false;
  }
  uint32_t magic = 0;
  uint16_t count = 0;
  uint16_t w = 0;
  uint16_t h = 0;
  memcpy(&magic, hdr, 4);
  memcpy(&count, hdr + 4, 2);
  memcpy(&w, hdr + 6, 2);
  memcpy(&h, hdr + 8, 2);
  if (magic != kPictureMagic || w != pageW || h != pageH || id > count) {
    return false;
  }
  const uint64_t slot = static_cast<uint64_t>(kPictureSlotMeta) + static_cast<uint64_t>(need);
  const uint64_t off = static_cast<uint64_t>(kPictureHeader) + static_cast<uint64_t>(id - 1) * slot + kPictureSlotMeta;
  if (off + need > 0xFFFFFFFFull || !f.seekSet(static_cast<size_t>(off))) {
    return false;
  }
  return f.read(dst, need) == static_cast<int>(need);
}

bool pictureSize(const char* path, const uint16_t id, int* w, int* h) {
  if (!path || !w || !h || id == 0 || id > kMaxPictures) {
    return false;
  }
  HalFile f;
  if (!Storage.openFileForRead("PIC", path, f)) {
    return false;
  }
  uint8_t hdr[10];
  if (f.read(hdr, sizeof hdr) != static_cast<int>(sizeof hdr)) {
    return false;
  }
  uint32_t magic = 0;
  uint16_t count = 0;
  uint16_t pw = 0;
  uint16_t ph = 0;
  memcpy(&magic, hdr, 4);
  memcpy(&count, hdr + 4, 2);
  memcpy(&pw, hdr + 6, 2);
  memcpy(&ph, hdr + 8, 2);
  if (magic != kPictureMagic || id > count || pw == 0 || ph == 0) {
    return false;
  }
  uint8_t dim[4];
  const uint64_t slot = pictureSlotBytes(pw, ph);
  const uint64_t off = static_cast<uint64_t>(kPictureHeader) + static_cast<uint64_t>(id - 1) * slot;
  if (off + sizeof dim > 0xFFFFFFFFull || !f.seekSet(static_cast<size_t>(off)) ||
      f.read(dim, sizeof dim) != static_cast<int>(sizeof dim)) {
    return false;
  }
  uint16_t sw = 0;
  uint16_t sh = 0;
  memcpy(&sw, dim, 2);
  memcpy(&sh, dim + 2, 2);
  if (sw == 0 || sh == 0) {
    return false;
  }
  *w = sw;
  *h = sh;
  return true;
}

}  // namespace ts
