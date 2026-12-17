#include "ReadFace.h"
#include "TtcUtil.h"

#include <EpdFontFamily.h>
#include <FontAlloc.h>
#include <Gfx.h>
#include <HalTime.h>
#include <Logging.h>
#include <Utf8.h>
#include <esp_heap_caps.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// Copying a 5 MB face plus the 1 MB glyph cache does not fit in 8 MB PSRAM.
// Larger faces stream. `glyf` stays on the card; the other tables are cached.
constexpr uint32_t kResidentMax = 2 * 1024 * 1024;
constexpr uint32_t kCacheBudget = 1024 * 1024;
// 0.32 coverage cut (82/255): preserves thin Mincho hairlines while keeping
// dense kanji interior counters open on the 1-bit panel.
constexpr uint8_t kInkThreshold = 82;
constexpr int kMaxSfntTables = 64;

uint32_t tag4(const char a, const char b, const char c, const char d) {
  return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) | static_cast<uint8_t>(d);
}

uint32_t be32at(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

uint16_t be16at(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }

bool readFully(HalFile& file, const uint32_t off, uint8_t* dst, const uint32_t n) {
  uint32_t got = 0;
  while (got < n) {
    if (!file.seekSet(off + got)) {
      return false;
    }
    const int r = file.read(dst + got, n - got);
    if (r <= 0) {
      return false;
    }
    got += static_cast<uint32_t>(r);
  }
  return true;
}

// Lower rank stays when the cache budget is tight. `glyf` is never cached.
int tableRank(const uint32_t tag) {
  if (tag == tag4('h', 'e', 'a', 'd')) return 0;
  if (tag == tag4('m', 'a', 'x', 'p')) return 1;
  if (tag == tag4('l', 'o', 'c', 'a')) return 2;
  if (tag == tag4('h', 'h', 'e', 'a')) return 3;
  if (tag == tag4('h', 'm', 't', 'x')) return 4;
  if (tag == tag4('c', 'm', 'a', 'p')) return 5;
  if (tag == tag4('O', 'S', '/', '2')) return 6;
  if (tag == tag4('n', 'a', 'm', 'e')) return 7;
  if (tag == tag4('G', 'S', 'U', 'B')) return 8;
  if (tag == tag4('v', 'h', 'e', 'a')) return 9;
  if (tag == tag4('v', 'm', 't', 'x')) return 10;
  if (tag == tag4('c', 'v', 't', ' ')) return 11;
  if (tag == tag4('f', 'p', 'g', 'm')) return 12;
  if (tag == tag4('p', 'r', 'e', 'p')) return 13;
  if (tag == tag4('g', 'a', 's', 'p')) return 14;
  if (tag == tag4('G', 'P', 'O', 'S')) return 15;
  if (tag == tag4('p', 'o', 's', 't')) return 16;
  return 100;
}

bool skipTable(const uint32_t tag) {
  return tag == tag4('g', 'l', 'y', 'f') || tag == tag4('C', 'F', 'F', ' ') || tag == tag4('C', 'F', 'F', '2');
}
constexpr uint16_t kMaxCached = 4096;

// Smooth FreeType coverage (0..255) quantized at kInkThreshold into 1-bit ink.
uint8_t quantize(const uint8_t coverage) { return coverage >= kInkThreshold ? 1 : 0; }

unsigned rowBytesOf(const unsigned em) { return (em + 7u) / 8u; }

uint16_t slotStride(const uint8_t em) {
  return static_cast<uint16_t>(rowBytesOf(em) * em);
}

uint8_t pixelAt(const uint8_t* slot, const uint8_t em, const int x, const int y) {
  if (x < 0 || y < 0 || x >= em || y >= em) {
    return 0;
  }
  const unsigned rowBytes = rowBytesOf(em);
  const uint8_t b = slot[static_cast<unsigned>(y) * rowBytes + static_cast<unsigned>(x) / 8u];
  return (b & static_cast<uint8_t>(0x80u >> (static_cast<unsigned>(x) & 7u))) != 0 ? 1 : 0;
}

void putPixel(uint8_t* slot, const uint8_t em, const int x, const int y, const uint8_t v) {
  if (v == 0) {
    return;
  }
  const unsigned rowBytes = rowBytesOf(em);
  uint8_t& b = slot[static_cast<unsigned>(y) * rowBytes + static_cast<unsigned>(x) / 8u];
  b = static_cast<uint8_t>(b | (0x80u >> (static_cast<unsigned>(x) & 7u)));
}

void paintRowBits(uint8_t* row, const int rowBits, int x, const uint8_t* src, int nBits, const bool black) {
  int s = 0;
  if (x < 0) {
    s = -x;
    nBits -= s;
    x = 0;
  }
  if (nBits <= 0 || x >= rowBits) {
    return;
  }
  if (nBits > rowBits - x) {
    nBits = rowBits - x;
  }
  while (nBits > 0) {
    const int dOff = x & 7;
    const int sOff = s & 7;
    int take = 8 - dOff;
    if (take > 8 - sOff) {
      take = 8 - sOff;
    }
    if (take > nBits) {
      take = nBits;
    }
    uint8_t chunk = static_cast<uint8_t>(src[s >> 3] << sOff);
    chunk = static_cast<uint8_t>(chunk >> dOff);
    const uint8_t m = static_cast<uint8_t>(((1u << take) - 1u) << (8 - dOff - take));
    const uint8_t bits = static_cast<uint8_t>(chunk & m);
    if (black) {
      row[x >> 3] &= static_cast<uint8_t>(~bits);
    } else {
      row[x >> 3] |= bits;
    }
    x += take;
    s += take;
    nBits -= take;
  }
}

void fillRowMask(uint8_t* mask, const uint8_t* src, const uint8_t em, const int rowBytes) {
  memset(mask, 0, 8);
  int gx = 0;
  for (int b = 0; b < rowBytes && gx < em; ++b) {
    const uint8_t s = src[b];
    for (int n = 0; n < 8 && gx < em; ++n, ++gx) {
      if ((s & static_cast<uint8_t>(0x80u >> n)) != 0) {
        mask[gx >> 3] |= static_cast<uint8_t>(1u << (7 - (gx & 7)));
      }
    }
  }
}

void* cacheAlloc(const size_t bytes) {
#if defined(ESP_PLATFORM) && defined(BOARD_HAS_PSRAM)
  return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
  void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) {
    p = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
  }
  return p;
#endif
}

void encodeUtf8Cp(const uint32_t cp, char out[5]) {
  if (cp < 0x80) {
    out[0] = static_cast<char>(cp);
    out[1] = '\0';
  } else if (cp < 0x800) {
    out[0] = static_cast<char>(0xC0u | (cp >> 6));
    out[1] = static_cast<char>(0x80u | (cp & 0x3Fu));
    out[2] = '\0';
  } else if (cp < 0x10000) {
    out[0] = static_cast<char>(0xE0u | (cp >> 12));
    out[1] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
    out[2] = static_cast<char>(0x80u | (cp & 0x3Fu));
    out[3] = '\0';
  } else if (cp <= 0x10FFFF) {
    out[0] = static_cast<char>(0xF0u | (cp >> 18));
    out[1] = static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = static_cast<char>(0x80u | (cp & 0x3Fu));
    out[4] = '\0';
  } else {
    out[0] = '\0';
  }
}

uint16_t capFor(const uint32_t budget, const uint16_t stride) {
  if (stride == 0 || budget < stride) {
    return 0;
  }
  uint32_t cap = budget / stride;
  if (cap > kMaxCached) {
    cap = kMaxCached;
  }
  return static_cast<uint16_t>(cap);
}

}  // namespace

unsigned long ReadFace::streamRead(void* ctx, const unsigned long offset, unsigned char* buffer,
                                  const unsigned long count) {
  auto* self = static_cast<ReadFace*>(ctx);
  if (count == 0 || !buffer) {
    return 0;
  }
  const uint64_t totalVirtual = static_cast<uint64_t>(self->fileSize) + self->ttcHeaderLen;
  unsigned long done = 0;
  while (done < count) {
    const uint64_t vpos64 = static_cast<uint64_t>(offset) + done;
    if (vpos64 >= totalVirtual) {
      break;
    }
    if (vpos64 < self->ttcHeaderLen) {
      const uint32_t vpos = static_cast<uint32_t>(vpos64);
      unsigned long n = count - done;
      const unsigned long avail = self->ttcHeaderLen - vpos;
      if (n > avail) {
        n = avail;
      }
      memcpy(buffer + done, self->ttcHeader + vpos, n);
      done += n;
      continue;
    }
    const uint64_t pos64 = vpos64 - self->ttcHeaderLen;
    if (pos64 >= self->fileSize) {
      break;
    }
    const uint32_t pos = static_cast<uint32_t>(pos64);
    const uint8_t* hit = nullptr;
    unsigned long have = 0;
    for (uint8_t i = 0; i < self->spanCount; ++i) {
      const CacheSpan& span = self->spans[i];
      if (pos < span.fileOff || span.len == 0) {
        continue;
      }
      const uint32_t delta = pos - span.fileOff;
      if (delta >= span.len) {
        continue;
      }
      hit = self->fileBytes + span.cacheOff + delta;
      have = span.len - delta;
      break;
    }
    if (hit) {
      unsigned long n = count - done;
      if (n > have) {
        n = have;
      }
      memcpy(buffer + done, hit, n);
      done += n;
      continue;
    }
    unsigned long hole = count - done;
    const unsigned long fileRem = self->fileSize - pos;
    if (hole > fileRem) {
      hole = fileRem;
    }
    for (uint8_t i = 0; i < self->spanCount; ++i) {
      const CacheSpan& span = self->spans[i];
      if (span.fileOff > pos && span.fileOff - pos < hole) {
        hole = span.fileOff - pos;
      }
    }
    if (!self->file.isOpen() || hole == 0) {
      break;
    }
    const unsigned long tSd = micros();
    unsigned long got = 0;
    while (got < hole) {
      if (!self->file.seekSet(pos + got)) {
        break;
      }
      const int n = self->file.read(buffer + done + got, hole - got);
      if (n <= 0) {
        break;
      }
      got += static_cast<unsigned long>(n);
    }
    self->statSdUs += static_cast<uint32_t>(micros() - tSd);
    ++self->statSdReads;
    if (got == 0) {
      break;
    }
    self->statSdBytes += static_cast<uint32_t>(got);
    done += got;
    if (got < hole) {
      break;
    }
  }
  return done;
}

bool ReadFace::load(const char* path, const uint32_t lruMaxBytes, const bool wantRubyMap, const int faceIndex,
                    const uint8_t emPx) {
  close();
  lruLimit = lruMaxBytes ? lruMaxBytes : kLruBytes;
  wantRuby = wantRubyMap;
  faceIndex_ = faceIndex > 0 ? faceIndex : 0;
  emPx_ = (emPx >= 20 && emPx <= 64) ? emPx : kEmPx;
  rubyEmPx_ = static_cast<uint8_t>((emPx_ + 1) / 2);
  if (!path || path[0] == '\0') {
    error = "no font path";
    return false;
  }
  snprintf(filepath, sizeof(filepath), "%s", path);
  if (!Storage.openFileForRead("FONT", filepath, file)) {
    error = "font missing";
    LOG_ERR("FONT", "open %s failed", filepath);
    return false;
  }
  fileSize = static_cast<uint32_t>(file.fileSize());
  if (fileSize < 16) {
    error = "font tiny";
    close();
    return false;
  }
  if (faceIndex_ > 0) {
    // At most 1036 bytes in PSRAM so FreeInkFont (hardcoded to face 0) opens TTC face N.
    ttcHeader = static_cast<uint8_t*>(fiFontMalloc(ttc::kMaxVirtualHeader));
    if (!ttcHeader) {
      LOG_ERR("FONT", "OOM ttc header (%u B)", static_cast<unsigned>(ttc::kMaxVirtualHeader));
      error = "out of memory";
      close();
      return false;
    }
    if (!ttc::buildVirtualHeader(file, fileSize, faceIndex_, ttcHeader, ttc::kMaxVirtualHeader, ttcHeaderLen)) {
      LOG_ERR("FONT", "TTC face %d invalid in %s", faceIndex_, filepath);
      error = "face index";
      close();
      return false;
    }
  }
  // A contiguous file seeks in either direction without walking the FAT.
  // Uploads larger than the preallocate cap may still be fragmented.
  file.probeContiguous();
  if (!loadBytes()) {
    close();
    return false;
  }
  if (!initFaces()) {
    // A resident copy that ran out of PSRAM can still open as a stream.
    if (!lastOpenOom || streamed) {
      close();
      return false;
    }
    freeFaces();
    freeBytes();
    streamed = true;
    if (!reopenFile() || !loadTableCache() || !initFaces()) {
      close();
      return false;
    }
  }
  opened = true;
  error = "";
  LOG_INF("FONT", "Loaded %s#%d %s %u KB em=%u ruby=%u", filepath, faceIndex_, streamed ? "stream" : "resident",
          static_cast<unsigned>(fileSize / 1024), emPx_, rubyEmPx_);
  return true;
}

void ReadFace::close() {
  opened = false;
  freeFaces();
  freeBytes();
  fiFontFree(ttcHeader);
  ttcHeader = nullptr;
  ttcHeaderLen = 0;
  faceIndex_ = 0;
  releaseFile();
  freeLru();
  fileSize = 0;
  cacheBytes = 0;
  spanCount = 0;
  streamed = false;
  lastOpenOom = false;
  filepath[0] = '\0';
  statHit = statMiss = statFf = statBlocked = 0;
  statSdReads = statSdBytes = statSdUs = 0;
}

void ReadFace::releaseFile() {
  if (file.isOpen()) {
    file.close();
  }
}

bool ReadFace::reopenFile() {
  if (!streamed) {
    return fileBytes != nullptr;
  }
  if (file.isOpen()) {
    return true;
  }
  if (filepath[0] == '\0') {
    error = "font missing";
    return false;
  }
  if (!Storage.openFileForRead("FONT", filepath, file)) {
    error = "font missing";
    return false;
  }
  file.probeContiguous();
  return true;
}

bool ReadFace::loadBytes() {
  freeBytes();
  const size_t spiram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  const size_t reserve = static_cast<size_t>(lruLimit) + (wantRuby ? kRubyLruBytes : 0) + 512 * 1024;
  if (fileSize <= kResidentMax && spiram >= static_cast<size_t>(fileSize) + reserve) {
    const int resident = loadResident();
    if (resident > 0) {
      streamed = false;
      return true;
    }
    if (resident < 0) {
      return false;
    }
  }
  streamed = true;
  return loadTableCache();
}

int ReadFace::loadResident() {
  fileBytes = static_cast<uint8_t*>(fiFontMalloc(fileSize));
  if (!fileBytes) {
    return 0;
  }
  if (!readFully(file, 0, fileBytes, fileSize)) {
    freeBytes();
    error = "font read";
    return -1;
  }
  spans[0].fileOff = 0;
  spans[0].cacheOff = 0;
  spans[0].len = fileSize;
  spanCount = 1;
  cacheBytes = fileSize;
  releaseFile();
  return 1;
}

bool ReadFace::loadTableCache() {
  freeBytes();
  if (!file.isOpen() || fileSize < 12) {
    return true;
  }
  uint32_t sfnt = 0;
  uint32_t numFonts = 0;
  if (!ttc::resolveFace(file, fileSize, faceIndex_, sfnt, numFonts)) {
    return true;
  }
  if (sfnt > fileSize || fileSize - sfnt < 12) {
    return true;
  }
  uint8_t sh[12]{};
  if (!readFully(file, sfnt, sh, sizeof(sh))) {
    return true;
  }
  uint16_t nTables = be16at(sh + 4);
  if (nTables > kMaxSfntTables) {
    nTables = kMaxSfntTables;
  }
  const uint32_t dirLen = 12u + static_cast<uint32_t>(nTables) * 16u;
  if (dirLen > fileSize - sfnt) {
    return true;
  }
  uint8_t dir[12 + kMaxSfntTables * 16];
  if (!readFully(file, sfnt, dir, dirLen)) {
    return true;
  }

  struct Rec {
    uint32_t tag = 0;
    uint32_t off = 0;
    uint32_t len = 0;
    int rank = 100;
    bool keep = false;
  };
  Rec recs[kMaxSfntTables];
  int nRec = 0;
  for (uint16_t i = 0; i < nTables; ++i) {
    const uint8_t* rec = dir + 12 + static_cast<uint32_t>(i) * 16;
    const uint32_t tag = be32at(rec);
    const uint32_t off = be32at(rec + 8);
    const uint32_t len = be32at(rec + 12);
    if (skipTable(tag) || len == 0 || len > kCacheBudget || off > fileSize || len > fileSize - off) {
      continue;
    }
    recs[nRec].tag = tag;
    recs[nRec].off = off;
    recs[nRec].len = len;
    recs[nRec].rank = tableRank(tag);
    ++nRec;
  }

  struct Range {
    uint32_t off = 0;
    uint32_t len = 0;
  };
  const bool keepDir = dirLen > 0 && dirLen <= kCacheBudget && sfnt <= fileSize && dirLen <= fileSize - sfnt;
  const uint32_t headLen = sfnt == 0 ? 0 : (sfnt < 16 ? sfnt : 16);
  auto buildSpans = [&](Range* out, int& nOut) {
    Range raw[kMaxSfntTables + 2];
    int nRaw = 0;
    if (headLen > 0) {
      raw[nRaw++] = Range{0, headLen};
    }
    if (keepDir) {
      raw[nRaw++] = Range{sfnt, dirLen};
    }
    for (int i = 0; i < nRec; ++i) {
      if (recs[i].keep) {
        raw[nRaw++] = Range{recs[i].off, recs[i].len};
      }
    }
    for (int i = 1; i < nRaw; ++i) {
      Range key = raw[i];
      int j = i;
      while (j > 0 && raw[j - 1].off > key.off) {
        raw[j] = raw[j - 1];
        --j;
      }
      raw[j] = key;
    }
    nOut = 0;
    for (int i = 0; i < nRaw; ++i) {
      if (raw[i].len == 0) {
        continue;
      }
      if (nOut == 0 || raw[i].off > out[nOut - 1].off + out[nOut - 1].len + 3) {
        out[nOut++] = raw[i];
        continue;
      }
      const uint32_t endA = out[nOut - 1].off + out[nOut - 1].len;
      const uint32_t endB = raw[i].off + raw[i].len;
      const uint32_t end = endA > endB ? endA : endB;
      out[nOut - 1].len = end - out[nOut - 1].off;
    }
  };

  uint32_t used = (headLen > 0 ? headLen : 0) + (keepDir ? dirLen : 0);
  int order[kMaxSfntTables];
  for (int i = 0; i < nRec; ++i) {
    order[i] = i;
  }
  for (int i = 1; i < nRec; ++i) {
    const int key = order[i];
    int j = i;
    while (j > 0) {
      const Rec& a = recs[order[j - 1]];
      const Rec& b = recs[key];
      const bool worse = a.rank > b.rank || (a.rank == b.rank && a.len > b.len);
      if (!worse) {
        break;
      }
      order[j] = order[j - 1];
      --j;
    }
    order[j] = key;
  }
  for (int i = 0; i < nRec; ++i) {
    Rec& rec = recs[order[i]];
    if (used > kCacheBudget || rec.len > kCacheBudget - used) {
      continue;
    }
    rec.keep = true;
    used += rec.len;
  }

  auto sumSpans = [](const Range* ranges, const int nRanges, uint32_t& outTotal) -> bool {
    uint32_t sum = 0;
    for (int i = 0; i < nRanges; ++i) {
      if (ranges[i].len > kCacheBudget - sum) {
        return false;
      }
      sum += ranges[i].len;
    }
    outTotal = sum;
    return true;
  };

  Range merged[kMaxSfntTables + 2];
  int nMerged = 0;
  uint32_t total = 0;
  buildSpans(merged, nMerged);
  while (nMerged > kMaxSpans || !sumSpans(merged, nMerged, total)) {
    int worst = -1;
    for (int i = 0; i < nRec; ++i) {
      if (!recs[i].keep) {
        continue;
      }
      if (worst < 0 || recs[i].rank > recs[worst].rank ||
          (recs[i].rank == recs[worst].rank && recs[i].len > recs[worst].len)) {
        worst = i;
      }
    }
    if (worst < 0) {
      return true;
    }
    recs[worst].keep = false;
    buildSpans(merged, nMerged);
  }
  if (nMerged == 0 || total == 0) {
    return true;
  }
  const size_t spiram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  if (spiram < static_cast<size_t>(total) + 64 * 1024) {
    return true;
  }
  fileBytes = static_cast<uint8_t*>(fiFontMalloc(total));
  if (!fileBytes) {
    return true;
  }
  uint32_t cursor = 0;
  for (int i = 0; i < nMerged; ++i) {
    if (!readFully(file, merged[i].off, fileBytes + cursor, merged[i].len)) {
      freeBytes();
      return true;
    }
    spans[spanCount].fileOff = merged[i].off;
    spans[spanCount].cacheOff = cursor;
    spans[spanCount].len = merged[i].len;
    ++spanCount;
    cursor += merged[i].len;
  }
  cacheBytes = total;
  LOG_INF("FONT", "Cached %u KB of font tables in %u spans", static_cast<unsigned>(cacheBytes / 1024), spanCount);
  return true;
}

const uint8_t* ReadFace::cachedRange(const uint32_t off, const uint32_t n) const {
  if (!fileBytes || n == 0) {
    return nullptr;
  }
  for (uint8_t i = 0; i < spanCount; ++i) {
    const CacheSpan& span = spans[i];
    if (off < span.fileOff || span.len == 0) {
      continue;
    }
    const uint32_t delta = off - span.fileOff;
    if (delta < span.len && n <= span.len - delta) {
      return fileBytes + span.cacheOff + delta;
    }
  }
  return nullptr;
}

void ReadFace::freeBytes() {
  fiFontFree(fileBytes);
  fileBytes = nullptr;
  cacheBytes = 0;
  spanCount = 0;
}

bool ReadFace::initFaces() {
  lastOpenOom = false;
  freeink::font::FtFont::RenderOptions options;
  options.hinting = freeink::font::FtFont::HintingMode::Auto;
  options.monochrome = false;
  options.stemDarkening = true;
  auto openFace = [&](freeink::font::FtFont& face, const uint16_t px) {
    const bool useStream = streamed || ttcHeaderLen > 0;
    const unsigned long vSize = static_cast<unsigned long>(fileSize) + ttcHeaderLen;
    const bool ok =
        useStream ? face.initStream(&ReadFace::streamRead, this, vSize, px) : face.init(fileBytes, fileSize, px);
    if (!ok) {
      return false;
    }
    face.setRenderOptions(options);
    face.setGposByteBudget(0);
    face.setGsubByteBudget(0);
    return true;
  };
  auto noteOom = [&](const freeink::font::FtFont& face) {
    lastOpenOom = face.lastInitFailure() == freeink::font::FtFont::InitFailure::Allocation || face.lastInitError() == 0x40;
  };
  if (!openFace(bodyFace, emPx_)) {
    noteOom(bodyFace);
    error = "font parse";
    LOG_ERR("FONT", "FreeType open failed (%s, init %d err %d)", filepath, static_cast<int>(bodyFace.lastInitFailure()),
            bodyFace.lastInitError());
    return false;
  }
  if (wantRuby && !openFace(rubyFace, rubyEmPx_)) {
    noteOom(rubyFace);
    error = "ruby face";
    LOG_ERR("FONT", "Ruby face failed err %d", rubyFace.lastInitError());
    freeFaces();
    return false;
  }
  loadVert();
  facesReady = true;
  return true;
}

void ReadFace::freeFaces() {
  clearVert();
  bodyFace.deinit();
  rubyFace.deinit();
  facesReady = false;
}

void ReadFace::releaseMaps() { freeFaces(); }

bool ReadFace::restoreMaps() {
  if (facesReady) {
    return true;
  }
  if (!opened) {
    error = "not loaded";
    return false;
  }
  return initFaces();
}

void ReadFace::freeLru() {
  freeTable(bodyLru);
  freeTable(rubyLru);
}

uint16_t ReadFace::glyphId(const uint32_t cp) const {
  if (!facesReady || cp == 0) {
    return 0xFFFF;
  }
  const auto id = bodyFace.glyphId(cp);
  if (id == 0 || id >= 0xFFFF) {
    return 0xFFFF;
  }
  return static_cast<uint16_t>(id);
}

uint16_t ReadFace::rubySlot(const uint16_t bodyId) const {
  if (!wantRuby || !facesReady || bodyId == 0xFFFF) {
    return 0xFFFF;
  }
  return bodyId;
}

bool ReadFace::allocTable(Lru& t, const uint16_t cap, const uint16_t stride) {
  if (cap == 0 || stride == 0) {
    return false;
  }
  t.pixels = static_cast<uint8_t*>(cacheAlloc(static_cast<size_t>(cap) * stride));
  t.entries = static_cast<LruEntry*>(cacheAlloc(sizeof(LruEntry) * cap));
  if (!t.pixels || !t.entries) {
    freeTable(t);
    return false;
  }
  memset(t.entries, 0, sizeof(LruEntry) * cap);
  for (uint16_t i = 0; i < cap; ++i) {
    t.entries[i].id = 0xFFFF;
  }
  t.cap = cap;
  t.used = 0;
  t.clock = 1;
  t.stride = stride;
  return true;
}

void ReadFace::freeTable(Lru& t) {
  heap_caps_free(t.pixels);
  heap_caps_free(t.entries);
  t.pixels = nullptr;
  t.entries = nullptr;
  t.cap = 0;
  t.used = 0;
  t.clock = 1;
  t.stride = 0;
}

bool ReadFace::allocLru() {
  if (bodyLru.pixels) {
    return true;
  }
  const uint16_t bodyStride = slotStride(emPx_);
  const uint16_t rubyStride = slotStride(rubyEmPx_);
  if (wantRuby) {
    uint32_t rubyBudget = kRubyLruBytes;
    if (rubyBudget > lruLimit) {
      rubyBudget = lruLimit / 4;
    }
    const uint16_t cap = capFor(rubyBudget, rubyStride);
    if (cap == 0 || !allocTable(rubyLru, cap, rubyStride)) {
      LOG_ERR("FONT", "ruby cache oom stride=%u", rubyStride);
    }
  }
  const uint16_t cap = capFor(lruLimit, bodyStride);
  if (cap == 0 || !allocTable(bodyLru, cap, bodyStride)) {
    LOG_ERR("FONT", "body cache oom cap=%u stride=%u", cap, bodyStride);
    error = "lru oom";
    freeLru();
    return false;
  }
  LOG_INF("FONT", "Cache body %u x %u ruby %u x %u", bodyLru.cap, bodyLru.stride, rubyLru.cap, rubyLru.stride);
  return true;
}

bool ReadFace::rasterizeSlot(const uint16_t bodyId, const bool ruby, uint8_t* dest, const bool bold) {
  freeink::font::FtFont& face = ruby ? rubyFace : bodyFace;
  const uint8_t em = ruby ? rubyEmPx_ : emPx_;
  const uint16_t stride = slotStride(em);
  memset(dest, 0, stride);
  if (!facesReady || (ruby && !wantRuby)) {
    return false;
  }
  freeink::font::FtFont::RenderOptions options;
  options.hinting = freeink::font::FtFont::HintingMode::Auto;
  options.monochrome = false;
  options.stemDarkening = true;
  options.embolden26_6 = bold ? static_cast<int32_t>(em) * 4 : 0;
  face.setRenderOptions(options);
  const freeink::font::GlyphBitmap* glyph = face.rasterizeGlyph26_6(bodyId, static_cast<uint32_t>(em) << 6);
  if (bold) {
    options.embolden26_6 = 0;
    face.setRenderOptions(options);
  }
  if (!glyph) {
    ++statFf;
    LOG_ERR("FONT", "raster %u %s failed (%d)", bodyId, ruby ? "ruby" : "body", face.lastGlyphError());
    return false;
  }
  if (!glyph->pixels || glyph->width == 0 || glyph->height == 0) {
    return true;
  }
  const int ox = (static_cast<int>(em) - static_cast<int>(glyph->width)) / 2;
  const int oy = (static_cast<int>(em) - static_cast<int>(glyph->height)) / 2;
  for (int sy = 0; sy < static_cast<int>(glyph->height); ++sy) {
    const int dy = oy + sy;
    if (dy < 0 || dy >= em) {
      continue;
    }
    const uint8_t* row = glyph->pixels + static_cast<unsigned>(sy) * glyph->width;
    for (int sx = 0; sx < static_cast<int>(glyph->width); ++sx) {
      const int dx = ox + sx;
      if (dx < 0 || dx >= em) {
        continue;
      }
      const uint8_t v = quantize(row[sx]);
      if (v != 0) {
        putPixel(dest, em, dx, dy, v);
      }
    }
  }
  return true;
}

bool ReadFace::probe(const uint16_t bodyId, const bool ruby, SlotProbe& out) const {
  out = {};
  const Lru& t = ruby ? rubyLru : bodyLru;
  const uint8_t* slot = nullptr;
  for (uint16_t i = 0; i < t.used; ++i) {
    if (t.entries[i].id == bodyId && t.entries[i].style == 0) {
      slot = t.pixels + static_cast<size_t>(i) * t.stride;
      break;
    }
  }
  if (!slot || t.stride == 0) {
    return false;
  }
  out.cached = true;
  uint32_t hash = 2166136261u;
  for (uint16_t i = 0; i < t.stride; ++i) {
    hash ^= slot[i];
    hash *= 16777619u;
  }
  out.hash = hash;
  const uint8_t em = ruby ? rubyEmPx_ : emPx_;
  out.area = static_cast<uint16_t>(em * em);
  uint16_t ink = 0;
  for (int y = 0; y < em; ++y) {
    for (int x = 0; x < em; ++x) {
      if (pixelAt(slot, em, x, y) != 0) {
        ++ink;
      }
    }
  }
  out.ink = ink;
  return true;
}

ReadFace::CacheStats ReadFace::cacheStats() const {
  CacheStats s;
  s.bodyUsed = bodyLru.used;
  s.bodyCap = bodyLru.cap;
  s.rubyUsed = rubyLru.used;
  s.rubyCap = rubyLru.cap;
  s.hits = statHit;
  s.misses = statMiss;
  s.rejected = statFf;
  s.blocked = statBlocked;
  s.sdReads = statSdReads;
  s.sdBytes = statSdBytes;
  s.sdUs = statSdUs;
  return s;
}

const uint8_t* ReadFace::cacheIn(Lru& t, const uint16_t bodyId, const bool ruby, const uint8_t style) {
  if (!t.pixels || t.cap == 0) {
    return nullptr;
  }
  auto stampRecency = [&](const uint16_t idx) {
    if (t.clock == 0xFFFF) {
      for (uint16_t j = 0; j < t.used; ++j) {
        t.entries[j].recency = static_cast<uint16_t>(t.entries[j].recency / 2);
      }
      t.clock = 0x8000;
    }
    t.entries[idx].recency = ++t.clock;
  };
  uint16_t victim = 0;
  uint16_t oldest = 0xFFFF;
  for (uint16_t i = 0; i < t.used; ++i) {
    if (t.entries[i].id == bodyId && t.entries[i].style == style) {
      stampRecency(i);
      ++statHit;
      return t.pixels + static_cast<size_t>(i) * t.stride;
    }
    if (t.entries[i].recency <= oldest) {
      oldest = t.entries[i].recency;
      victim = i;
    }
  }
  if (!allowSdReads && streamed) {
    ++statBlocked;
    return nullptr;
  }
  ++statMiss;
  uint16_t slot = victim;
  if (t.used < t.cap) {
    slot = t.used++;
  }
  uint8_t* dest = t.pixels + static_cast<size_t>(slot) * t.stride;
  if (!rasterizeSlot(bodyId, ruby, dest, style != 0)) {
    t.entries[slot].id = 0xFFFF;
    t.entries[slot].style = 0;
    if (slot == t.used - 1 && t.used > 0) {
      --t.used;
    }
    return nullptr;
  }
  t.entries[slot].id = bodyId;
  t.entries[slot].style = style;
  stampRecency(slot);
  return dest;
}

const uint8_t* ReadFace::cacheSlot(const uint16_t bodyId, const bool ruby, const uint8_t style) {
  if (!bodyLru.pixels && !allocLru()) {
    return nullptr;
  }
  return cacheIn(ruby ? rubyLru : bodyLru, bodyId, ruby, style);
}

void ReadFace::prewarm(const uint16_t* bodyIds, const uint16_t count, const bool ruby) {
  if (!bodyIds || count == 0 || !opened) {
    return;
  }
  const unsigned long t0 = millis();
  uint16_t hits = 0;
  uint16_t misses = 0;
  uint16_t order[256];
  uint16_t n = 0;
  for (uint16_t i = 0; i < count && n < 256; ++i) {
    const uint16_t id = bodyIds[i];
    bool dup = false;
    for (uint16_t j = 0; j < n; ++j) {
      if (order[j] == id) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      order[n++] = id;
    }
  }
  for (uint16_t i = 0; i < n; ++i) {
    if (ruby && rubySlot(order[i]) == 0xFFFF) {
      continue;
    }
    const Lru& table = ruby ? rubyLru : bodyLru;
    bool hit = false;
    for (uint16_t k = 0; k < table.used; ++k) {
      if (table.entries[k].id == order[i] && table.entries[k].style == 0) {
        hit = true;
        break;
      }
    }
    if (hit) {
      ++hits;
    } else {
      ++misses;
    }
    (void)cacheSlot(order[i], ruby);
  }
  LOG_INF("FONT", "prewarm %s n=%u hit=%u miss=%u %lums", ruby ? "ruby" : "body", n, hits, misses, millis() - t0);
}

bool ReadFace::blit(Gfx& gfx, const int x, const int y, const uint16_t bodyId, const bool ruby, const bool rotate90,
                   const uint8_t style) {
  const uint8_t* slot = cacheSlot(bodyId, ruby, style);
  if (!slot) {
    return false;
  }
  const uint8_t em = ruby ? rubyEmPx_ : emPx_;
  if (em == 0) {
    return false;
  }
  uint8_t* fb = gfx.frameBuffer();
  if (!fb) {
    return false;
  }
  const int stride = gfx.stride();
  const int pw = gfx.fbWidth();
  const int ph = gfx.fbHeight();
  const int rowBytes = static_cast<int>(rowBytesOf(em));

  if (rotate90) {
    uint8_t mask[8];
    for (int gy = 0; gy < em; ++gy) {
      const int phyY = ph - x - em + gy;
      if (phyY < 0 || phyY >= ph) {
        continue;
      }
      fillRowMask(mask, slot + gy * rowBytes, em, rowBytes);
      paintRowBits(fb + phyY * stride, pw, y, mask, em, true);
    }
    return true;
  }

  for (int gy = 0; gy < em; ++gy) {
    const int phyX = y + gy;
    if (phyX < 0 || phyX >= pw) {
      continue;
    }
    const uint8_t clr = static_cast<uint8_t>(~(1u << (7 - (phyX & 7))));
    const int col = phyX >> 3;
    const uint8_t* src = slot + gy * rowBytes;
    int gx = 0;
    for (int b = 0; b < rowBytes && gx < em; ++b) {
      const uint8_t s = src[b];
      for (int n = 0; n < 8 && gx < em; ++n, ++gx) {
        if ((s & static_cast<uint8_t>(0x80u >> n)) == 0) {
          continue;
        }
        const int phyY = ph - 1 - x - gx;
        if (phyY < 0 || phyY >= ph) {
          continue;
        }
        fb[phyY * stride + col] &= clr;
      }
    }
  }
  return true;
}

bool ReadFace::blitBox(Gfx& gfx, const int x, const int y, const uint16_t bodyId, const int size) {
  if (size <= 0) {
    return false;
  }
  const uint8_t* slot = cacheSlot(bodyId, false);
  if (!slot) {
    return false;
  }
  const uint8_t em = emPx_;
  if (em == 0) {
    return false;
  }
  if (size == static_cast<int>(em)) {
    return blit(gfx, x, y, bodyId, false, false);
  }
  for (int dy = 0; dy < size; ++dy) {
    const int y0 = dy * static_cast<int>(em) / size;
    const int y1 = (dy + 1) * static_cast<int>(em) / size;
    for (int dx = 0; dx < size; ++dx) {
      const int x0 = dx * static_cast<int>(em) / size;
      const int x1 = (dx + 1) * static_cast<int>(em) / size;
      bool ink = false;
      for (int sy = y0; sy < y1 && !ink; ++sy) {
        for (int sx = x0; sx < x1; ++sx) {
          if (pixelAt(slot, em, sx, sy) != 0) {
            ink = true;
            break;
          }
        }
      }
      if (ink) {
        gfx.drawPixel(x + dx, y + dy, true);
      }
    }
  }
  return true;
}

bool ReadFace::blitUi(Gfx& gfx, const int x, const int y, const uint16_t bodyId, const int size, const bool black) {
  if (size <= 0) {
    return false;
  }
  const uint8_t* slot = cacheSlot(bodyId, false);
  if (!slot) {
    return false;
  }
  const uint8_t em = emPx_;
  if (em == 0) {
    return false;
  }
  if (size == static_cast<int>(em)) {
    for (int gy = 0; gy < em; ++gy) {
      for (int gx = 0; gx < em; ++gx) {
        if (pixelAt(slot, em, gx, gy) != 0) {
          gfx.drawPixel(x + gx, y + gy, black);
        }
      }
    }
    return true;
  }
  for (int dy = 0; dy < size; ++dy) {
    const int y0 = dy * static_cast<int>(em) / size;
    const int y1 = (dy + 1) * static_cast<int>(em) / size;
    for (int dx = 0; dx < size; ++dx) {
      const int x0 = dx * static_cast<int>(em) / size;
      const int x1 = (dx + 1) * static_cast<int>(em) / size;
      bool ink = false;
      for (int sy = y0; sy < y1 && !ink; ++sy) {
        for (int sx = x0; sx < x1; ++sx) {
          if (pixelAt(slot, em, sx, sy) != 0) {
            ink = true;
            break;
          }
        }
      }
      if (ink) {
        gfx.drawPixel(x + dx, y + dy, black);
      }
    }
  }
  return true;
}

int ReadFace::drawUtf8(Gfx& gfx, const int fontId, const int x, const int y, const char* text, const bool black,
                      const int maxX) {
  if (!text || text[0] == '\0') {
    return 0;
  }
  const EpdFontFamily* family = gfx.font(fontId);
  if (!opened) {
    if (maxX <= 0) {
      gfx.drawText(fontId, x, y, text, black);
      return gfx.textWidth(fontId, text);
    }
    int cursorX = x;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
    uint32_t cp = 0;
    while ((cp = utf8NextCodepoint(&p))) {
      if (utf8IsCombiningMark(cp)) {
        continue;
      }
      int est = 0;
      if (family && family->hasCodepoint(cp)) {
        const EpdGlyph* g = family->getGlyph(cp);
        est = g ? fp4::toPixel(g->advanceX) : 0;
      } else {
        char u8[5];
        encodeUtf8Cp(cp, u8);
        est = gfx.textWidth(fontId, u8);
      }
      if (est > 0 && cursorX + est > maxX) {
        break;
      }
      const int adv = gfx.drawCodepoint(fontId, cursorX, y, cp, black);
      if (adv <= 0) {
        continue;
      }
      cursorX += adv;
      if (cursorX >= maxX) {
        break;
      }
    }
    return cursorX - x;
  }
  const int lineH = family ? family->getData()->advanceY : 16;
  const int asc = family ? family->getData()->ascender : 12;
  int cell = asc > 0 ? asc : lineH;
  if (emPx_ > 0 && emPx_ < cell) {
    cell = emPx_;
  }
  const int cjkY = y + (lineH - cell) / 2;
  int cursorX = x;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
  uint32_t cp = 0;
  while ((cp = utf8NextCodepoint(&p))) {
    if (utf8IsCombiningMark(cp)) {
      continue;
    }
    if (family && family->hasCodepoint(cp)) {
      const EpdGlyph* g = family->getGlyph(cp);
      const int adv = g ? fp4::toPixel(g->advanceX) : 0;
      if (adv <= 0) {
        continue;
      }
      if (maxX > 0 && cursorX + adv > maxX) {
        break;
      }
      gfx.drawCodepoint(fontId, cursorX, y, cp, black);
      cursorX += adv;
      continue;
    }
    const uint16_t id = glyphId(cp);
    if (id != 0xFFFF) {
      if (maxX > 0 && cursorX + cell > maxX) {
        break;
      }
      blitUi(gfx, cursorX, cjkY, id, cell, black);
      cursorX += cell;
      continue;
    }
    if (maxX > 0) {
      char u8[5];
      encodeUtf8Cp(cp, u8);
      const int w = gfx.textWidth(fontId, u8);
      if (w > 0 && cursorX + w > maxX) {
        break;
      }
    }
    const int adv = gfx.drawCodepoint(fontId, cursorX, y, cp, black);
    if (adv <= 0) {
      continue;
    }
    cursorX += adv;
    if (maxX > 0 && cursorX >= maxX) {
      break;
    }
  }
  return cursorX - x;
}

namespace {

constexpr uint32_t kTagVert = 0x76657274u;
constexpr uint32_t kTagVrt2 = 0x76727432u;
constexpr int kMaxVertPairs = 4096;
constexpr int kMaxVertSubs = 8;
constexpr uint32_t kMaxGsubBytes = 1024u * 1024u;

struct VertSet {
  struct Sub {
    uint16_t* from;
    uint16_t* to;
    uint16_t n;
  };
  Sub subs[kMaxVertSubs];
  int nsubs;
};

struct VertPair {
  uint16_t from;
  uint16_t to;
};

struct GsubView {
  const uint8_t* p;
  size_t n;
  bool u16(const size_t off, uint16_t& o) const {
    if (off > n || n - off < 2) {
      return false;
    }
    o = static_cast<uint16_t>((p[off] << 8) | p[off + 1]);
    return true;
  }
  bool u32(const size_t off, uint32_t& o) const {
    if (off > n || n - off < 4) {
      return false;
    }
    o = (static_cast<uint32_t>(p[off]) << 24) | (static_cast<uint32_t>(p[off + 1]) << 16) |
        (static_cast<uint32_t>(p[off + 2]) << 8) | p[off + 3];
    return true;
  }
};

uint32_t be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }

int cmpVertPair(const void* a, const void* b) {
  const uint16_t fa = static_cast<const VertPair*>(a)->from;
  const uint16_t fb = static_cast<const VertPair*>(b)->from;
  if (fa < fb) {
    return -1;
  }
  if (fa > fb) {
    return 1;
  }
  return 0;
}

void freeVert(VertSet* v) {
  if (!v) {
    return;
  }
  for (int i = 0; i < v->nsubs; ++i) {
    heap_caps_free(v->subs[i].from);
    heap_caps_free(v->subs[i].to);
  }
  heap_caps_free(v);
}

bool pushVertPair(VertPair* pairs, int& n, const uint16_t from, const uint16_t to) {
  if (from == 0 || from == to || n >= kMaxVertPairs) {
    return n < kMaxVertPairs;
  }
  pairs[n].from = from;
  pairs[n].to = to;
  ++n;
  return true;
}

template <typename Fn>
bool eachCovered(const GsubView& g, const size_t off, Fn fn) {
  uint16_t fmt = 0;
  uint16_t count = 0;
  if (!g.u16(off, fmt) || !g.u16(off + 2, count)) {
    return false;
  }
  if (fmt == 1) {
    for (uint16_t i = 0; i < count; ++i) {
      uint16_t gid = 0;
      if (!g.u16(off + 4 + static_cast<size_t>(i) * 2, gid)) {
        return false;
      }
      fn(gid, i);
    }
    return true;
  }
  if (fmt == 2) {
    for (uint16_t i = 0; i < count; ++i) {
      const size_t rec = off + 4 + static_cast<size_t>(i) * 6;
      uint16_t start = 0;
      uint16_t end = 0;
      uint16_t index = 0;
      if (!g.u16(rec, start) || !g.u16(rec + 2, end) || !g.u16(rec + 4, index)) {
        return false;
      }
      if (end < start) {
        return false;
      }
      for (uint32_t gid = start; gid <= end; ++gid) {
        fn(static_cast<uint16_t>(gid), static_cast<uint16_t>(index + (gid - start)));
        if (gid == 0xFFFFu) {
          break;
        }
      }
    }
    return true;
  }
  return false;
}

bool addVertSub(VertSet* set, VertPair* pairs, int n) {
  if (n <= 0 || set->nsubs >= kMaxVertSubs) {
    return false;
  }
  qsort(pairs, static_cast<size_t>(n), sizeof(VertPair), cmpVertPair);
  int w = 0;
  for (int i = 0; i < n; ++i) {
    if (w > 0 && pairs[i].from == pairs[w - 1].from) {
      continue;
    }
    pairs[w++] = pairs[i];
  }
  auto* from = static_cast<uint16_t*>(cacheAlloc(static_cast<size_t>(w) * sizeof(uint16_t)));
  auto* to = static_cast<uint16_t*>(cacheAlloc(static_cast<size_t>(w) * sizeof(uint16_t)));
  if (!from || !to) {
    heap_caps_free(from);
    heap_caps_free(to);
    return false;
  }
  for (int i = 0; i < w; ++i) {
    from[i] = pairs[i].from;
    to[i] = pairs[i].to;
  }
  VertSet::Sub& sub = set->subs[set->nsubs];
  sub.from = from;
  sub.to = to;
  sub.n = static_cast<uint16_t>(w);
  ++set->nsubs;
  return true;
}

bool parseSingle(const GsubView& g, const size_t off, VertSet* set, VertPair* pairs) {
  uint16_t fmt = 0;
  uint16_t cov = 0;
  int n = 0;
  if (!g.u16(off, fmt) || !g.u16(off + 2, cov)) {
    return false;
  }
  if (fmt == 1) {
    uint16_t deltaU = 0;
    if (!g.u16(off + 4, deltaU)) {
      return false;
    }
    const int16_t delta = static_cast<int16_t>(deltaU);
    if (!eachCovered(g, off + cov, [&](const uint16_t gid, const uint16_t) {
          const int to = static_cast<int>(gid) + static_cast<int>(delta);
          if (to > 0 && to <= 0xFFFF) {
            pushVertPair(pairs, n, gid, static_cast<uint16_t>(to));
          }
        })) {
      return false;
    }
  } else if (fmt == 2) {
    uint16_t count = 0;
    if (!g.u16(off + 4, count)) {
      return false;
    }
    if (!eachCovered(g, off + cov, [&](const uint16_t gid, const uint16_t index) {
          uint16_t to = 0;
          if (index < count && g.u16(off + 6 + static_cast<size_t>(index) * 2, to)) {
            pushVertPair(pairs, n, gid, to);
          }
        })) {
      return false;
    }
  } else {
    return false;
  }
  if (n > 0) {
    addVertSub(set, pairs, n);
  }
  return true;
}

void parseLookup(const GsubView& g, const size_t lookOff, VertSet* set, VertPair* pairs) {
  uint16_t type = 0;
  uint16_t nsub = 0;
  if (!g.u16(lookOff, type) || !g.u16(lookOff + 4, nsub)) {
    return;
  }
  for (uint16_t i = 0; i < nsub && set->nsubs < kMaxVertSubs; ++i) {
    uint16_t rel = 0;
    if (!g.u16(lookOff + 6 + static_cast<size_t>(i) * 2, rel)) {
      return;
    }
    const size_t sub = lookOff + rel;
    if (type == 1) {
      parseSingle(g, sub, set, pairs);
    } else if (type == 7) {
      uint16_t extFmt = 0;
      uint16_t extType = 0;
      uint32_t extOff = 0;
      if (!g.u16(sub, extFmt) || !g.u16(sub + 2, extType) || !g.u32(sub + 4, extOff)) {
        continue;
      }
      if (extFmt == 1 && extType == 1 && extOff <= g.n && sub <= g.n - extOff) {
        parseSingle(g, sub + extOff, set, pairs);
      }
    }
  }
}

int findVertInLangSys(const GsubView& g, const size_t lsOff, const uint16_t featOff, const uint16_t featCount) {
  uint16_t reqIdx = 0;
  uint16_t fCount = 0;
  if (!g.u16(lsOff + 2, reqIdx) || !g.u16(lsOff + 4, fCount)) {
    return -1;
  }
  int vrt2 = -1;
  auto checkFeat = [&](const uint16_t fi) -> int {
    if (fi >= featCount) {
      return -1;
    }
    uint32_t tag = 0;
    if (!g.u32(static_cast<size_t>(featOff) + 2 + static_cast<size_t>(fi) * 6, tag)) {
      return -1;
    }
    if (tag == kTagVert) {
      return static_cast<int>(fi);
    }
    if (tag == kTagVrt2 && vrt2 < 0) {
      vrt2 = static_cast<int>(fi);
    }
    return -1;
  };
  if (reqIdx != 0xFFFFu) {
    const int hit = checkFeat(reqIdx);
    if (hit >= 0) {
      return hit;
    }
  }
  for (uint16_t i = 0; i < fCount; ++i) {
    uint16_t fi = 0;
    if (!g.u16(lsOff + 6 + static_cast<size_t>(i) * 2, fi)) {
      break;
    }
    const int hit = checkFeat(fi);
    if (hit >= 0) {
      return hit;
    }
  }
  return vrt2;
}

int findVertInScript(const GsubView& g, const size_t stOff, const uint16_t featOff, const uint16_t featCount) {
  uint16_t defOff = 0;
  uint16_t langCount = 0;
  if (!g.u16(stOff, defOff) || !g.u16(stOff + 2, langCount)) {
    return -1;
  }
  const uint32_t kTagJan = tag4('J', 'A', 'N', ' ');
  for (uint16_t i = 0; i < langCount; ++i) {
    const size_t rec = stOff + 4 + static_cast<size_t>(i) * 6;
    uint32_t ltag = 0;
    uint16_t lrel = 0;
    if (!g.u32(rec, ltag) || !g.u16(rec + 4, lrel)) {
      break;
    }
    if (ltag == kTagJan) {
      const int hit = findVertInLangSys(g, stOff + lrel, featOff, featCount);
      if (hit >= 0) {
        return hit;
      }
      break;
    }
  }
  if (defOff != 0) {
    return findVertInLangSys(g, stOff + defOff, featOff, featCount);
  }
  return -1;
}

int findPreferredVertFeature(const GsubView& g, const uint16_t scriptOff, const uint16_t featOff,
                             const uint16_t featCount) {
  uint16_t scriptCount = 0;
  if (!g.u16(scriptOff, scriptCount)) {
    return -1;
  }
  const uint32_t preferred[3] = {tag4('h', 'a', 'n', 'i'), tag4('k', 'a', 'n', 'a'), tag4('D', 'F', 'L', 'T')};
  for (uint32_t want : preferred) {
    for (uint16_t si = 0; si < scriptCount; ++si) {
      const size_t rec = static_cast<size_t>(scriptOff) + 2 + static_cast<size_t>(si) * 6;
      uint32_t stag = 0;
      uint16_t srel = 0;
      if (!g.u32(rec, stag) || !g.u16(rec + 4, srel)) {
        break;
      }
      if (stag == want) {
        const int hit = findVertInScript(g, static_cast<size_t>(scriptOff) + srel, featOff, featCount);
        if (hit >= 0) {
          return hit;
        }
        break;
      }
    }
  }
  return -1;
}

VertSet* buildVert(const uint8_t* buf, const size_t len) {
  auto* set = static_cast<VertSet*>(cacheAlloc(sizeof(VertSet)));
  auto* pairs = static_cast<VertPair*>(cacheAlloc(sizeof(VertPair) * kMaxVertPairs));
  if (!set || !pairs) {
    heap_caps_free(set);
    heap_caps_free(pairs);
    return nullptr;
  }
  memset(set, 0, sizeof(VertSet));
  GsubView g{buf, len};
  uint16_t scriptOff = 0;
  uint16_t featOff = 0;
  uint16_t lookOff = 0;
  uint16_t featCount = 0;
  uint16_t lookCount = 0;
  if (!g.u16(4, scriptOff) || !g.u16(6, featOff) || !g.u16(8, lookOff) || !g.u16(featOff, featCount) ||
      !g.u16(lookOff, lookCount)) {
    heap_caps_free(pairs);
    freeVert(set);
    return nullptr;
  }
  int featIndex = findPreferredVertFeature(g, scriptOff, featOff, featCount);
  if (featIndex < 0) {
    for (uint16_t fi = 0; fi < featCount; ++fi) {
      const size_t rec = static_cast<size_t>(featOff) + 2 + static_cast<size_t>(fi) * 6;
      uint32_t tag = 0;
      if (!g.u32(rec, tag)) {
        break;
      }
      if (tag == kTagVert) {
        featIndex = static_cast<int>(fi);
        break;
      }
      if (tag == kTagVrt2 && featIndex < 0) {
        featIndex = static_cast<int>(fi);
      }
    }
  }
  if (featIndex >= 0) {
    const size_t rec = static_cast<size_t>(featOff) + 2 + static_cast<size_t>(featIndex) * 6;
    uint16_t frel = 0;
    uint16_t nlook = 0;
    if (g.u16(rec + 4, frel) && g.u16(static_cast<size_t>(featOff) + frel + 2, nlook)) {
      const size_t feature = static_cast<size_t>(featOff) + frel;
      for (uint16_t li = 0; li < nlook && set->nsubs < kMaxVertSubs; ++li) {
        uint16_t which = 0;
        uint16_t lrel = 0;
        if (!g.u16(feature + 4 + static_cast<size_t>(li) * 2, which)) {
          break;
        }
        if (which >= lookCount || !g.u16(static_cast<size_t>(lookOff) + 2 + static_cast<size_t>(which) * 2, lrel)) {
          continue;
        }
        parseLookup(g, static_cast<size_t>(lookOff) + lrel, set, pairs);
      }
    }
  }
  heap_caps_free(pairs);
  if (set->nsubs == 0) {
    freeVert(set);
    return nullptr;
  }
  return set;
}

}  // namespace

void ReadFace::clearVert() {
  freeVert(static_cast<VertSet*>(vert));
  vert = nullptr;
}

bool ReadFace::readFont(const uint32_t off, uint8_t* dst, const uint32_t n) {
  if (n == 0) {
    return true;
  }
  if (!dst) {
    return false;
  }
  return streamRead(this, off, dst, n) == n;
}

void ReadFace::loadVert() {
  clearVert();
  uint8_t hdr[12]{};
  if (!readFont(0, hdr, sizeof(hdr))) {
    return;
  }
  uint32_t sfnt = 0;
  if (hdr[0] == 't' && hdr[1] == 't' && hdr[2] == 'c' && hdr[3] == 'f') {
    if (be32(hdr + 8) < 1) {
      return;
    }
    uint8_t ent[4]{};
    if (!readFont(12, ent, sizeof(ent))) {
      return;
    }
    sfnt = be32(ent);
  }
  uint8_t sh[12]{};
  if (!readFont(sfnt, sh, sizeof(sh))) {
    return;
  }
  uint16_t nTables = be16(sh + 4);
  if (nTables > 64) {
    nTables = 64;
  }
  uint32_t off = 0;
  uint32_t len = 0;
  bool found = false;
  for (uint16_t i = 0; i < nTables; ++i) {
    uint8_t rec[16]{};
    if (!readFont(sfnt + 12 + static_cast<uint32_t>(i) * 16, rec, sizeof(rec))) {
      return;
    }
    if (rec[0] == 'G' && rec[1] == 'S' && rec[2] == 'U' && rec[3] == 'B') {
      off = be32(rec + 8);
      len = be32(rec + 12);
      found = true;
      break;
    }
  }
  if (!found || len < 10 || len > kMaxGsubBytes) {
    return;
  }
  const uint32_t rawOff = off >= ttcHeaderLen ? off - ttcHeaderLen : off;
  const uint8_t* hit = cachedRange(rawOff, len);
  uint8_t* owned = nullptr;
  const uint8_t* view = hit;
  if (!view) {
    owned = static_cast<uint8_t*>(cacheAlloc(len));
    if (!owned || !readFont(off, owned, len)) {
      heap_caps_free(owned);
      return;
    }
    view = owned;
  }
  vert = buildVert(view, len);
  heap_caps_free(owned);
  const auto* set = static_cast<const VertSet*>(vert);
  if (set && set->nsubs > 0) {
    LOG_INF("FONT", "vert subs %d", set->nsubs);
  }
}

uint16_t ReadFace::vertOf(const uint16_t gid) const {
  const auto* v = static_cast<const VertSet*>(vert);
  if (!v || gid == 0) {
    return gid;
  }
  uint16_t g = gid;
  for (int s = 0; s < v->nsubs; ++s) {
    const VertSet::Sub& sub = v->subs[s];
    int lo = 0;
    int hi = sub.n;
    while (lo < hi) {
      const int mid = lo + (hi - lo) / 2;
      if (sub.from[mid] < g) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    if (lo < sub.n && sub.from[lo] == g) {
      g = sub.to[lo];
    }
  }
  return g;
}

int16_t ReadFace::advancePx(const uint32_t cp, const int px) {
  if (!facesReady || px < 1) {
    return 0;
  }
  int size = px;
  if (size > 255) {
    size = 255;
  }
  return bodyFace.advance(cp, static_cast<uint16_t>(size), 0);
}

bool ReadFace::blitCell(Gfx& gfx, const int x, const int y, const int cellW, const int cellH, const uint16_t bodyId,
                       int px, const bool vertical, const bool bold, const bool rotate90, const bool yakumono) {
  if (!facesReady || cellW < 1 || cellH < 1 || bodyId == 0 || bodyId == 0xFFFF) {
    return false;
  }
  if (px < 1) {
    px = 1;
  }
  if (px > 128) {
    px = 128;
  }
  uint16_t gid = bodyId;
  bool slide = false;
  if (vertical) {
    const uint16_t v = vertOf(gid);
    if (v != 0 && v != gid) {
      gid = v;
      slide = true;
    }
  }
  // A full em keeps the centered cache, including a separate bold entry.
  if (!slide && !rotate90 && px == static_cast<int>(emPx_) && cellW == px && cellH == px) {
    return blit(gfx, x, y, gid, false, false, bold ? 1 : 0);
  }

  freeink::font::FtFont::RenderOptions options;
  options.hinting = freeink::font::FtFont::HintingMode::Auto;
  options.monochrome = false;
  options.stemDarkening = true;
  options.embolden26_6 = bold ? px * 4 : 0;
  bodyFace.setRenderOptions(options);
  freeink::font::FtFont::LineMetrics lm{};
  const bool haveLm = bodyFace.lineMetrics26_6(static_cast<uint32_t>(px) << 6, lm);
  const freeink::font::GlyphBitmap* glyph = bodyFace.rasterizeGlyph26_6(gid, static_cast<uint32_t>(px) << 6);
  options.embolden26_6 = 0;
  bodyFace.setRenderOptions(options);
  if (!glyph || !glyph->pixels || glyph->width == 0 || glyph->height == 0) {
    return glyph != nullptr;
  }

  const uint8_t* bits = glyph->pixels;
  const int bw = glyph->width;
  const int bh = glyph->height;

  auto stamp = [&](const int ox, const int oy) {
    for (int gy = 0; gy < bh; ++gy) {
      const int dy = oy + gy;
      if (dy < 0 || dy >= cellH) {
        continue;
      }
      const uint8_t* row = bits + static_cast<size_t>(gy) * static_cast<size_t>(bw);
      for (int gx = 0; gx < bw; ++gx) {
        const int dx = ox + gx;
        if (dx < 0 || dx >= cellW) {
          continue;
        }
        if (quantize(row[gx]) == 0) {
          continue;
        }
        gfx.drawPixel(x + dx, y + dy, true);
      }
    }
  };

  // 90° CW rotated vertical Latin: align on a shared baseline so descenders
  // (e.g. 'p') extend left (-x) and '.' sits on the baseline with 'a'.
  if (rotate90 && !slide) {
    int ascent = haveLm ? static_cast<int>(lm.ascender26_6 >> 6) : 0;
    int descent = haveLm ? static_cast<int>(-(lm.descender26_6 >> 6)) : 0;
    if (ascent < 0) ascent = 0;
    if (descent < 0) descent = 0;
    int ux0 = 0;
    int uy0 = 0;
    if (haveLm && ascent + descent > 0) {
      const int pad = (cellW - (ascent + descent)) / 2;
      const int baseline = cellW - descent - pad;
      const int adv = glyph->advance > 0 ? glyph->advance : px;
      const int penX = (cellH - adv) / 2;
      ux0 = penX + glyph->xoff;
      uy0 = baseline + glyph->yoff;
    } else {
      ux0 = (cellH - bw) / 2;
      uy0 = (cellW - bh) / 2;
    }
    for (int gy = 0; gy < bh; ++gy) {
      const int dx = cellW - 1 - (uy0 + gy);
      if (dx < 0 || dx >= cellW) {
        continue;
      }
      const uint8_t* row = bits + static_cast<size_t>(gy) * static_cast<size_t>(bw);
      for (int gx = 0; gx < bw; ++gx) {
        const int dy = ux0 + gx;
        if (dy < 0 || dy >= cellH) {
          continue;
        }
        if (quantize(row[gx]) == 0) {
          continue;
        }
        gfx.drawPixel(x + dx, y + dy, true);
      }
    }
    return true;
  }

  const bool center = !slide && (yakumono || (cellW == px && cellH == px));
  if (center || !haveLm) {
    stamp((cellW - bw) / 2, (cellH - bh) / 2);
    return true;
  }

  int ascent = static_cast<int>(lm.ascender26_6 >> 6);
  int descent = static_cast<int>(-(lm.descender26_6 >> 6));
  if (ascent < 0) {
    ascent = 0;
  }
  if (descent < 0) {
    descent = 0;
  }
  if (ascent + descent <= 0) {
    stamp((cellW - bw) / 2, (cellH - bh) / 2);
    return true;
  }
  const int boxW = slide ? px : cellW;
  const int boxH = slide ? px : cellH;
  const int pad = (boxH - (ascent + descent)) / 2;
  int baseline = boxH - descent - pad;
  if (slide && cellH < px) {
    const int top = -glyph->yoff;
    const int mid = top - static_cast<int>(glyph->height) / 2;
    const int centerY = (ascent - descent) / 2;
    if (mid < centerY) {
      baseline -= px - cellH;
    }
  }
  int adv = glyph->advance > 0 ? glyph->advance : px;
  const int penX = (boxW - adv) / 2;
  stamp(penX + glyph->xoff, baseline + glyph->yoff);
  return true;
}
