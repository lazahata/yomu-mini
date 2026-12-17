#include "TypesetBook.h"

#include "PicturePage.h"

#include <HalTime.h>
#include <Logging.h>
#include <ScratchHeap.h>
#include <X4cPins.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// Index records are 7 bytes, so the offset is not an aligned store.
void putU32(uint8_t* d, const uint32_t v) {
  d[0] = static_cast<uint8_t>(v);
  d[1] = static_cast<uint8_t>(v >> 8);
  d[2] = static_cast<uint8_t>(v >> 16);
  d[3] = static_cast<uint8_t>(v >> 24);
}

// A cover-only EPUB is a few picture atoms, well under the broken-ingest floor.
bool pictureSidecarFresh(const char* path, const uint16_t pageW, const uint16_t pageH) {
  HalFile f;
  uint8_t hdr[10];
  if (!path || !path[0] || pageW == 0 || pageH == 0 || !Storage.openFileForRead("TS", path, f) ||
      f.read(hdr, sizeof(hdr)) != static_cast<int>(sizeof(hdr))) {
    return false;
  }
  const uint32_t magic = static_cast<uint32_t>(hdr[0]) | (static_cast<uint32_t>(hdr[1]) << 8) |
                         (static_cast<uint32_t>(hdr[2]) << 16) | (static_cast<uint32_t>(hdr[3]) << 24);
  const uint16_t count = static_cast<uint16_t>(hdr[4] | (hdr[5] << 8));
  const uint16_t w = static_cast<uint16_t>(hdr[6] | (hdr[7] << 8));
  const uint16_t h = static_cast<uint16_t>(hdr[8] | (hdr[9] << 8));
  return magic == ts::kPictureMagic && count > 0 && w == pageW && h == pageH;
}

uint32_t pathHash(const char* path) {
  uint32_t h = 2166136261u;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(path); *p; ++p) {
    h ^= *p;
    h *= 16777619u;
  }
  return h;
}

void atomCacheName(char* out, const size_t outSize, const unsigned long hash, const char tag) {
  snprintf(out, outSize, "/.yomu/%c_%08lx.bin", tag, hash);
}

// Truncate or create `path`. A stuck exFAT directory entry (bitmap already
// clear, or dataLength past the allocated run) makes O_TRUNC fail in one
// sector even though the file still opens for read. Recover the card, delete,
// and try once more.
bool replaceAtomFile(const char* path) {
  HalFile f;
  if (Storage.openFileForWrite("TS", path, f)) {
    f.close();
    return true;
  }
  uint8_t sdErr = 0;
  Storage.recoverCard(&sdErr);
  const bool removed = Storage.remove(path);
  if (Storage.openFileForWrite("TS", path, f)) {
    f.close();
    LOG_INF("TS", "Replaced atom %s sd=0x%02X", path, sdErr);
    return true;
  }
  uint64_t freeB = 0;
  if (Storage.freeBytes(&freeB)) {
    LOG_ERR("TS", "Atom blocked %s sd=0x%02X removed=%d free=%lu KB", path, sdErr, removed ? 1 : 0,
            static_cast<unsigned long>(freeB / 1024));
  } else {
    LOG_ERR("TS", "Atom blocked %s sd=0x%02X removed=%d", path, sdErr, removed ? 1 : 0);
  }
  return false;
}

bool containsI(const char* hay, const char* needle) {
  if (!hay || !needle || !needle[0]) {
    return false;
  }
  const size_t nlen = strlen(needle);
  for (const char* p = hay; *p; ++p) {
    size_t i = 0;
    while (i < nlen && p[i]) {
      char a = p[i];
      char b = needle[i];
      if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
      if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
      if (a != b) break;
      ++i;
    }
    if (i == nlen) {
      return true;
    }
  }
  return false;
}

void copyBasename(char* out, const size_t outSize, const char* path) {
  const char* slash = strrchr(path, '/');
  const char* name = slash ? slash + 1 : path;
  snprintf(out, outSize, "%s", name);
  char* dot = strrchr(out, '.');
  if (dot) {
    *dot = '\0';
  }
}

// Chapter titles are short. The name buffer is 80 bytes including the NUL.
void appendHeadingCp(char* name, int& n, const uint32_t cp) {
  unsigned char tmp[4];
  int len = 0;
  if (cp < 0x80) {
    tmp[0] = static_cast<unsigned char>(cp);
    len = 1;
  } else if (cp < 0x800) {
    tmp[0] = static_cast<unsigned char>(0xC0 | (cp >> 6));
    tmp[1] = static_cast<unsigned char>(0x80 | (cp & 0x3F));
    len = 2;
  } else if (cp < 0x10000) {
    if (cp >= 0xD800 && cp <= 0xDFFF) {
      return;
    }
    tmp[0] = static_cast<unsigned char>(0xE0 | (cp >> 12));
    tmp[1] = static_cast<unsigned char>(0x80 | ((cp >> 6) & 0x3F));
    tmp[2] = static_cast<unsigned char>(0x80 | (cp & 0x3F));
    len = 3;
  } else if (cp <= 0x10FFFF) {
    tmp[0] = static_cast<unsigned char>(0xF0 | (cp >> 18));
    tmp[1] = static_cast<unsigned char>(0x80 | ((cp >> 12) & 0x3F));
    tmp[2] = static_cast<unsigned char>(0x80 | ((cp >> 6) & 0x3F));
    tmp[3] = static_cast<unsigned char>(0x80 | (cp & 0x3F));
    len = 4;
  } else {
    return;
  }
  if (n < 0 || n + len >= 80) {
    return;
  }
  for (int i = 0; i < len; ++i) {
    name[n++] = static_cast<char>(tmp[i]);
  }
  name[n] = 0;
}

}  // namespace

bool TypesetBook::endsWithI(const char* name, const char* ext) {
  const size_t n = strlen(name);
  const size_t e = strlen(ext);
  if (n < e) {
    return false;
  }
  for (size_t i = 0; i < e; ++i) {
    char a = name[n - e + i];
    if (a >= 'A' && a <= 'Z') {
      a = static_cast<char>(a - 'A' + 'a');
    }
    if (a != ext[i]) {
      return false;
    }
  }
  return true;
}

bool TypesetBook::isPalmBook(const char* path) {
  return path && (endsWithI(path, ".mobi") || endsWithI(path, ".azw3") || endsWithI(path, ".azw"));
}

uint32_t TypesetBook::fileSizeOf(const char* path) {
  HalFile f;
  if (!path || !Storage.openFileForRead("TS", path, f)) {
    return 0;
  }
  return static_cast<uint32_t>(f.fileSize());
}

bool TypesetBook::hasBookExt(const char* path) {
  return path && (endsWithI(path, ".txt") || endsWithI(path, ".epub") || isPalmBook(path));
}

void TypesetBook::indexPath(char* out, const size_t outSize) const {
  char face[9] = "00000000";
  font.metricsId(face, sizeof(face));
  if (layoutOpt.em != ReadFace::kEmPx || layoutOpt.margin != 0) {
    uint32_t h = static_cast<uint32_t>(strtoul(face, nullptr, 16));
    if (layoutOpt.em != ReadFace::kEmPx) {
      h ^= static_cast<uint32_t>(layoutOpt.em) * 0x85EBCA6Bu;
    }
    if (layoutOpt.margin != 0) {
      h ^= static_cast<uint32_t>(layoutOpt.margin) * 0xC2B2AE35u;
    }
    snprintf(face, sizeof(face), "%08lx", static_cast<unsigned long>(h));
  }
  snprintf(out, outSize, "/.yomu/t_%08lx_%s.bin", static_cast<unsigned long>(pathHash(filepath)), face);
}

void TypesetBook::chapterPath(char* out, const size_t outSize) const {
  snprintf(out, outSize, "/.yomu/c_%08lx.bin", static_cast<unsigned long>(pathHash(filepath)));
}

bool TypesetBook::loadFont(const char* fontPath, const int faceIndex, const uint8_t emPx) {
  if (!fontPath || fontPath[0] == '\0') {
    error = "font missing";
    return false;
  }
  LOG_INF("TS", "Font %s#%d em=%u", fontPath, faceIndex, emPx);
  if (!font.load(fontPath, ReadFace::kLruBytes, true, faceIndex, emPx)) {
    error = font.lastError()[0] ? font.lastError() : "font missing";
    return false;
  }
  loadGothic(fontPath, emPx);
  return true;
}

void TypesetBook::loadGothic(const char* primaryPath, const uint8_t emPx) {
  gothic.close();
  HalFile dir = Storage.open("/.yomu/fonts");
  if (!dir || !dir.isDirectory()) {
    return;
  }
  char name[HalFile::kMaxNameBytes];
  char candidate[192]{};
  for (HalFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
    if (file.isDirectory() || file.getName(name, sizeof(name)) == 0) {
      continue;
    }
    const bool fontFile =
        name[0] != '.' && (endsWithI(name, ".ttf") || endsWithI(name, ".otf") || endsWithI(name, ".ttc"));
    if (!fontFile || (!containsI(name, "gothic") && !containsI(name, "sans"))) {
      continue;
    }
    snprintf(candidate, sizeof(candidate), "/.yomu/fonts/%s", name);
    if (primaryPath && strcmp(candidate, primaryPath) == 0) {
      candidate[0] = '\0';
      continue;
    }
    break;
  }
  dir = HalFile();
  if (candidate[0] == '\0') {
    return;
  }
  if (gothic.load(candidate, ReadFace::kUiLruBytes, false, 0, emPx)) {
    LOG_INF("TS", "Gothic %s", candidate);
  } else {
    LOG_INF("TS", "Gothic skipped (%s)", gothic.lastError());
    gothic.close();
  }
}

void TypesetBook::releaseFaceMaps() {
  font.releaseMaps();
  if (gothic.loaded()) {
    gothic.releaseMaps();
  }
}

void TypesetBook::releaseFaceFile() {
  font.releaseFile();
  if (gothic.loaded()) {
    gothic.releaseFile();
  }
}

bool TypesetBook::reopenFaceFile() {
  if (!font.reopenFile()) {
    return false;
  }
  if (gothic.loaded() && !gothic.reopenFile()) {
    gothic.close();
  }
  return true;
}

bool TypesetBook::reopenFaceMaps() {
  if (!font.restoreMaps()) {
    return false;
  }
  if (gothic.loaded() && !gothic.restoreMaps()) {
    gothic.close();
  }
  return true;
}

bool TypesetBook::open(const char* path, ts::EpubBook::ProgressFn progress, void* progressCtx, const char* fontPath,
                      const uint32_t resumePage, const uint32_t resumeAtom, const int faceIndex, const uint8_t emPx,
                      const uint8_t marginPx) {
  close();
  if (!path || path[0] == '\0') {
    error = "no path";
    return false;
  }
  if (!hasBookExt(path)) {
    error = "unsupported book";
    return false;
  }
  snprintf(filepath, sizeof(filepath), "%s", path);
  copyBasename(bookTitle, sizeof(bookTitle), filepath);

  const unsigned long t0 = millis();
  ScratchHeap::reserve(x4c::kDisplayWidth, x4c::kDisplayHeight);

  const unsigned long tFont = millis();
  if (!loadFont(fontPath, faceIndex, emPx)) {
    LOG_ERR("TS", "Font load failed: %s", error);
    return false;
  }
  LOG_INF("TS", "time font %lums", millis() - tFont);

  layoutOpt.width = static_cast<int16_t>(x4c::kDisplayHeight);
  layoutOpt.height = static_cast<int16_t>(x4c::kDisplayWidth);
  layoutOpt.em = font.emPx();
  layoutOpt.margin = static_cast<int16_t>(marginPx);
  layoutOpt.hasRuby = true;
  layoutOpt.compactColumns = false;
  layoutOpt.mode = ts::WritingMode::VerticalRl;
  layoutOpt.measure = [](void* ctx, uint32_t cp, int16_t em) -> int16_t {
    if (!ctx || em <= 0) {
      return 0;
    }
    return static_cast<BookFace*>(ctx)->advancePx(cp, em);
  };
  layoutOpt.measureCtx = &font;

  const unsigned long hash = static_cast<unsigned long>(pathHash(filepath));
  char primary[64];
  char alt[64];
  atomCacheName(primary, sizeof(primary), hash, 'a');
  atomCacheName(alt, sizeof(alt), hash, 'b');
  snprintf(picturePath, sizeof(picturePath), "/.yomu/i_%08lx.bin", hash);
  Storage.ensureDirectoryExists("/.yomu");

  bookSrcSize = fileSizeOf(filepath);
  const uint32_t primarySize = fileSizeOf(primary);
  snprintf(atomPath, sizeof(atomPath), "%s", primary);
  sourceSize = primarySize;
  const bool sliced = endsWithI(filepath, ".epub") || isPalmBook(filepath);
  char cursorFile[64];
  cursorPath(cursorFile, sizeof(cursorFile));
  const bool cursorPresent = Storage.exists(cursorFile);
  loadCursor();
  bool fresh = atomCacheFresh();
  if (!fresh && Storage.exists(alt)) {
    snprintf(atomPath, sizeof(atomPath), "%s", alt);
    sourceSize = fileSizeOf(alt);
    fresh = atomCacheFresh();
    if (!fresh) {
      snprintf(atomPath, sizeof(atomPath), "%s", primary);
      sourceSize = primarySize;
    }
  }
  // A cursor that does not match this book file must not keep the old atoms.
  if (cursorPresent && !cursorOk) {
    fresh = false;
  }
  if (fresh && cursorOk && atomBytes >= 4 && sourceSize > atomBytes) {
    HalFile torn = Storage.open(atomPath, O_RDWR);
    if (!torn || !torn.truncate(atomBytes)) {
      fresh = false;
    } else {
      sourceSize = atomBytes;
      LOG_INF("TS", "Trimmed atom to cursor %lu", static_cast<unsigned long>(atomBytes));
    }
  }
  // A finished atom stays. A missing chapter sidecar used to force a full
  // reingest, which throws away a good page index (a long series is minutes).
  if (fresh && !cursorOk) {
    if (!loadChapterSidecar()) {
      LOG_INF("TS", "No chapter sidecar");
    }
  }

  bool rebuilt = false;
  if (fresh) {
    LOG_INF("TS", "time ingest 0ms skip (atom cache)");
    if (!cursorOk) {
      ingestDone = true;
      atomBytes = sourceSize;
    } else {
      ingestDone = spineCount > 0 && nextSpine >= spineCount;
    }
    if (!atoms.open(atomPath)) {
      error = "atom open";
      close();
      return false;
    }
    atomsLive = true;
    if (loadIndex() && buildFinished()) {
      if (chapterMarks.empty()) {
        loadChapterSidecar();
      }
      applyChapters();
      partialOpen = false;
      showPage = resumePage;
      opened = true;
      error = "";
      LOG_INF("TS", "Open %s pages=%u em=%u chapters=%u cache total %lums", filepath, pageCount(), layoutOpt.em,
              static_cast<unsigned>(chapters.size()), millis() - t0);
      return true;
    }
  } else {
    dropPartialCache();
    releaseFaceFile();
    if (!replaceAtomFile(atomPath)) {
      const char* other = strcmp(atomPath, primary) == 0 ? alt : primary;
      if (replaceAtomFile(other)) {
        snprintf(atomPath, sizeof(atomPath), "%s", other);
        LOG_INF("TS", "Atom cache %s", atomPath);
      } else {
        error = "atom file";
        close();
        return false;
      }
    }
    rebuilt = true;
    const unsigned long tIngest = millis();
    if (sliced) {
      if (!ingestSlice(1, progress, progressCtx)) {
        close();
        return false;
      }
    } else if (!ingestTxt()) {
      close();
      return false;
    } else {
      sourceSize = fileSizeOf(atomPath);
      atomBytes = sourceSize;
      ingestDone = true;
      if (!reopenAtoms()) {
        close();
        return false;
      }
    }
    LOG_INF("TS", "time ingest %lums slice", millis() - tIngest);
  }

  uint32_t target = rebuilt ? 0 : resumeAtom;
  if (!rebuilt && target == 0 && resumePage > 0) {
    uint32_t peeked = 0;
    if (peekAtom(resumePage, peeked)) {
      target = peeked;
    }
  }
  if (target < 4) {
    target = 4;
  }
  uint32_t origin = 4;
  uint16_t oSpine = 0;
  if (target > 4) {
    for (const auto& m : chapterMarks) {
      if (m.atomOff == 0xFFFFFFFFu || m.atomOff > target || m.atomOff < origin) {
        continue;
      }
      origin = m.atomOff;
      if (m.spine != 0xFFFFu) {
        oSpine = m.spine;
      }
    }
  }

  const unsigned long tIdx = millis();
  const bool haveWindow = indexFile && nPages > 0 && target >= originAtom;
  if (!haveWindow) {
    if (!beginRange(origin, oSpine)) {
      close();
      return false;
    }
  }
  const bool covered = indexUntil(target, progress, progressCtx);
  if (!covered && nPages == 0) {
    close();
    return false;
  }
  if (!frontFrozen) {
    freezeFront();
  }
  partialOpen = !buildFinished();
  if (pageCovers(target)) {
    showPage = globalForAtom(target);
  } else if (!rebuilt && resumePage >= frontPages && resumePage < static_cast<uint32_t>(frontPages) + nPages) {
    showPage = resumePage;
  } else {
    showPage = frontPages;
  }
  applyChapters();
  suspendIndex();
  opened = true;
  error = "";
  LOG_INF("TS", "time index %lums partial=%d pages=%u/%u", millis() - tIdx, partialOpen ? 1 : 0, nPages, pageCount());
  LOG_INF("TS", "Open %s pages=%u em=%u chapters=%u total %lums", filepath, pageCount(), layoutOpt.em,
          static_cast<unsigned>(chapters.size()), millis() - t0);
  return true;
}

void TypesetBook::close() {
  if (opened && !buildFinished()) {
    suspendIndex();
  }
  opened = false;
  atoms.close();
  atomsLive = false;
  font.close();
  gothic.close();
  indexFile.close();
  nPages = 0;
  indexBufN = 0;
  chapters.clear();
  chapterMarks.clear();
  sourceSize = 0;
  bookSrcSize = 0;
  ingestDone = false;
  coversEnd = false;
  pendingPage = false;
  frontFrozen = false;
  extendFailed = false;
  partialOpen = false;
  cursorOk = false;
  indexBase = kIndexPayload;
  nextSpine = 0;
  spineCount = 0;
  originSpine = 0;
  frontPages = 0;
  runMode = 0;
  originAtom = 4;
  indexedAtom = 4;
  atomBytes = 0;
  showPage = 0;
  loadedPage = 0xFFFFFFFFu;
  loadedCount = 0;
  loadedPicture = 0;
  pictureBits = nullptr;
  ScratchHeap::reserve(x4c::kDisplayWidth, x4c::kDisplayHeight);
}

bool TypesetBook::ingestTxt() {
  releaseFaceFile();
  HalFile in;
  if (!Storage.openFileForRead("TS", filepath, in)) {
    error = "text missing";
    return false;
  }
  in.probeContiguous();
  ts::Utf8AtomReader r;
  r.bind(&in);
  ts::AtomWriter w;
  if (!w.open(atomPath)) {
    error = "atom write";
    return false;
  }
  // ColumnBreak.cp == 1 is an in-memory heading flag. The atom file does not store it.
  constexpr int kMaxTextHeads = 64;
  chapterMarks.clear();
  chapterMarks.reserve(kMaxTextHeads);
  char heading[80]{};
  int headingN = 0;
  bool inHead = false;
  uint32_t headingAt = 0;
  auto finishHead = [&]() {
    if (!inHead) {
      return;
    }
    inHead = false;
    if (headingN <= 0 || static_cast<int>(chapterMarks.size()) >= kMaxTextHeads) {
      return;
    }
    ChapterMark m;
    m.atomOff = headingAt;
    std::memcpy(m.name, heading, sizeof(m.name));
    chapterMarks.push_back(m);
  };
  ts::Atom a{};
  uint32_t pos = 0;
  while (r.next(a, pos)) {
    if (a.kind == ts::AtomKind::ColumnBreak && a.cp == 1) {
      finishHead();
      inHead = true;
      headingN = 0;
      heading[0] = 0;
      headingAt = w.position();
    } else if (inHead && a.kind == ts::AtomKind::Ch) {
      appendHeadingCp(heading, headingN, a.cp);
    } else if (inHead && a.kind != ts::AtomKind::Space) {
      finishHead();
    }
    if (!w.write(a)) {
      error = w.diskFull() ? "disk full" : "atom write";
      w.close();
      if (atomPath[0]) {
        Storage.remove(atomPath);
      }
      return false;
    }
  }
  finishHead();
  w.close();
  if (!reopenFaceFile()) {
    error = "font maps";
    return false;
  }
  if (!chapterMarks.empty()) {
    saveChapterSidecar();
  }
  return true;
}

bool TypesetBook::saveChapterSidecar() const {
  char p[64];
  chapterPath(p, sizeof(p));
  HalFile f;
  if (!Storage.openFileForWrite("TS", p, f)) {
    return false;
  }
  const uint32_t magic = 0x33544843u;  // CHT3
  const uint16_t n = static_cast<uint16_t>(chapterMarks.size() > 512 ? 512 : chapterMarks.size());
  if (f.write(&magic, 4) != 4 || f.write(&n, 2) != 2) {
    return false;
  }
  for (uint16_t i = 0; i < n; ++i) {
    const size_t raw = strlen(chapterMarks[i].name);
    const uint8_t len = static_cast<uint8_t>(raw > 79 ? 79 : raw);
    if (f.write(&chapterMarks[i].atomOff, 4) != 4 || f.write(&len, 1) != 1) {
      return false;
    }
    if (len > 0 && f.write(chapterMarks[i].name, len) != len) {
      return false;
    }
  }
  return true;
}

bool TypesetBook::loadChapterSidecar() {
  char p[64];
  chapterPath(p, sizeof(p));
  HalFile f;
  if (!Storage.openFileForRead("TS", p, f)) {
    return false;
  }
  uint32_t magic = 0;
  uint16_t n = 0;
  if (f.read(&magic, 4) != 4 || magic != 0x33544843u || f.read(&n, 2) != 2 || n > 512) {
    return false;
  }
  chapterMarks.clear();
  chapterMarks.reserve(n);
  for (uint16_t i = 0; i < n; ++i) {
    ChapterMark m;
    uint8_t len = 0;
    if (f.read(&m.atomOff, 4) != 4 || f.read(&len, 1) != 1 || len >= sizeof(m.name)) {
      chapterMarks.clear();
      return false;
    }
    if (len > 0 && f.read(m.name, len) != static_cast<int>(len)) {
      chapterMarks.clear();
      return false;
    }
    m.name[len] = 0;
    chapterMarks.push_back(m);
  }
  return true;
}

const std::vector<ts::ChapterInfo>& TypesetBook::getChapters() {
  if (opened) {
    applyChapters();
  }
  return chapters;
}

void TypesetBook::applyChapters() {
  if (chapterMarks.empty() || nPages == 0 || !indexFile) {
    for (auto& ch : chapters) {
      ch.ready = false;
    }
    return;
  }
  // Rebuilding the titles allocates. The chapter screen holds this vector, and
  // a second copy of every name abort()s once the font cache has split the heap.
  if (chapters.size() != chapterMarks.size()) {
    chapters.clear();
    chapters.reserve(chapterMarks.size());
    for (const auto& m : chapterMarks) {
      ts::ChapterInfo ch;
      ch.name = m.name;
      chapters.push_back(std::move(ch));
    }
  }
  for (auto& ch : chapters) {
    ch.ready = false;
    ch.startPage = 0;
    ch.endPage = 0;
  }
  std::vector<uint16_t> order(chapterMarks.size());
  for (uint16_t i = 0; i < order.size(); ++i) {
    order[i] = i;
  }
  std::sort(order.begin(), order.end(), [&](const uint16_t a, const uint16_t b) {
    return chapterMarks[a].atomOff < chapterMarks[b].atomOff;
  });
  if (!indexFile.seekSet(indexBase)) {
    return;
  }
  uint8_t buf[7 * 32];
  uint16_t page = 0;
  size_t oi = 0;
  while (page < nPages && oi < order.size()) {
    const uint16_t room = static_cast<uint16_t>(nPages - page);
    const uint16_t want = room > 32 ? 32 : room;
    const int got = indexFile.read(buf, static_cast<size_t>(want) * 7);
    if (got < 7) {
      break;
    }
    const uint16_t nrec = static_cast<uint16_t>(static_cast<unsigned>(got) / 7);
    for (uint16_t r = 0; r < nrec && oi < order.size(); ++r) {
      const uint8_t* b = buf + static_cast<size_t>(r) * 7;
      const uint32_t off = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
                           (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
      while (oi < order.size()) {
        const uint32_t markAt = chapterMarks[order[oi]].atomOff;
        if (markAt == 0xFFFFFFFFu || markAt < originAtom) {
          ++oi;
          continue;
        }
        if (markAt >= off) {
          break;
        }
        chapters[order[oi]].startPage = page > 0 ? static_cast<uint16_t>(page - 1) : 0;
        chapters[order[oi]].ready = true;
        ++oi;
      }
      ++page;
    }
  }
  while (oi < order.size()) {
    const uint32_t markAt = chapterMarks[order[oi]].atomOff;
    const bool place =
        markAt != 0xFFFFFFFFu && markAt >= originAtom && (coversEnd || markAt < indexedAtom) && nPages > 0;
    if (place) {
      chapters[order[oi]].startPage = static_cast<uint16_t>(nPages - 1);
      chapters[order[oi]].ready = true;
    }
    ++oi;
  }
  const uint16_t last = static_cast<uint16_t>(nPages - 1);
  for (size_t i = 0; i < chapters.size(); ++i) {
    if (!chapters[i].ready) {
      continue;
    }
    uint16_t end = last;
    for (size_t j = i + 1; j < chapters.size(); ++j) {
      if (!chapters[j].ready) {
        continue;
      }
      end = chapters[j].startPage > chapters[i].startPage ? static_cast<uint16_t>(chapters[j].startPage - 1)
                                                         : chapters[i].startPage;
      break;
    }
    chapters[i].endPage = end;
  }
  for (auto& ch : chapters) {
    if (!ch.ready) {
      continue;
    }
    const uint32_t start = static_cast<uint32_t>(ch.startPage) + frontPages;
    const uint32_t end = static_cast<uint32_t>(ch.endPage) + frontPages;
    ch.startPage = static_cast<uint16_t>(start > 65535u ? 65535u : start);
    ch.endPage = static_cast<uint16_t>(end > 65535u ? 65535u : end);
  }
  LOG_INF("TS", "Chapters %u", static_cast<unsigned>(chapters.size()));
}

bool TypesetBook::atomCacheFresh() const {
  if (sourceSize == 0) {
    return false;
  }
  {
    HalFile atom;
    uint32_t magic = 0;
    if (!Storage.openFileForRead("TS", atomPath, atom) || atom.read(&magic, 4) != 4 || magic != ts::kAtomMagic) {
      return false;  // older than IRAF; rebuild atom cache
    }
  }
  if (isPalmBook(filepath)) {
    char plan[64];
    snprintf(plan, sizeof(plan), "/.yomu/m_%08lx.bin", static_cast<unsigned long>(pathHash(filepath)));
    HalFile planFile;
    uint8_t planMag[4];
    if (!Storage.openFileForRead("TS", plan, planFile) || planFile.read(planMag, 4) != 4 ||
        memcmp(planMag, ts::MobiBook::kPlanMagic, 4) != 0) {
      return false;
    }
  }
  // A cache-clear used to leave a file of page-breaks, about one byte each.
  // A real cover book is that small too, and its PIC3 header says so.
  // A resumed slice is also small until the next chapter is appended.
  if (!cursorOk && (endsWithI(filepath, ".epub") || isPalmBook(filepath)) && sourceSize < 2048 &&
      !pictureSidecarFresh(picturePath, static_cast<uint16_t>(layoutOpt.width),
                           static_cast<uint16_t>(layoutOpt.height))) {
    return false;
  }
  if (cursorOk && sourceSize < atomBytes) {
    return false;
  }
  char p[64];
  indexPath(p, sizeof(p));
  HalFile idx;
  if (!Storage.openFileForRead("TS", p, idx)) {
    return true;  // atoms exist; index will be rebuilt
  }
  uint32_t magic = 0;
  uint32_t atomSz = 0;
  uint32_t srcSz = 0;
  if (idx.read(&magic, 4) != 4) {
    return true;
  }
  if (magic == kIndexMagic || magic == kIndexPartial) {
    if (idx.read(&atomSz, 4) != 4) {
      return false;
    }
    if (magic == kIndexMagic && atomSz != sourceSize && !(cursorOk && sourceSize >= atomBytes && atomBytes >= 4)) {
      return false;
    }
    if (idx.read(&srcSz, 4) != 4 || (bookSrcSize != 0 && srcSz != bookSrcSize)) {
      return false;  // source book replaced
    }
  }
  return true;
}

bool TypesetBook::readPage(const uint32_t index, uint32_t& off, uint8_t& mode, uint16_t& pic) const {
  if (index >= nPages || !indexFile) {
    return false;
  }
  uint8_t b[7];
  const uint32_t at = indexBase + index * 7;
  if (!indexFile.seekSet(at) || indexFile.read(b, 7) != 7) {
    return false;
  }
  off = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) | (static_cast<uint32_t>(b[2]) << 16) |
        (static_cast<uint32_t>(b[3]) << 24);
  mode = b[4];
  pic = static_cast<uint16_t>(b[5] | (b[6] << 8));
  return true;
}

bool TypesetBook::flushIndex() {
  if (indexBufN == 0) {
    return true;
  }
  const uint32_t totalRecBytes = static_cast<uint32_t>(nPages) * 7u;
  if (!indexFile || totalRecBytes < indexBufN) {
    error = "index write";
    return false;
  }
  const uint32_t at = static_cast<uint32_t>(indexBase) + (totalRecBytes - indexBufN);
  if (!indexFile.seekSet(at) || indexFile.write(indexBuf, indexBufN) != indexBufN) {
    error = "index write";
    return false;
  }
  indexBufN = 0;
  return true;
}

bool TypesetBook::appendPage(const uint32_t off, const uint8_t mode, const uint16_t pic) {
  if (nPages >= kMaxPages) {
    error = "too many pages";
    return false;
  }
  if (indexBufN + 7 > sizeof(indexBuf) && !flushIndex()) {
    return false;
  }
  // Records are 7 bytes, so the offset is not aligned. Store it little-endian.
  uint8_t* d = indexBuf + indexBufN;
  putU32(d, off);
  d[4] = mode;
  d[5] = static_cast<uint8_t>(pic);
  d[6] = static_cast<uint8_t>(pic >> 8);
  indexBufN = static_cast<uint16_t>(indexBufN + 7);
  ++nPages;
  if ((nPages % 1024) == 0) {
    LOG_INF("TS", "index %u", nPages);
  }
  return true;
}

bool TypesetBook::setLastPicture(const uint16_t pic) {
  if (nPages == 0) {
    return true;
  }
  if (indexBufN >= 7) {
    indexBuf[indexBufN - 2] = static_cast<uint8_t>(pic);
    indexBuf[indexBufN - 1] = static_cast<uint8_t>(pic >> 8);
    return true;
  }
  const uint32_t end = indexBase + static_cast<uint32_t>(nPages) * 7;
  const uint8_t b[2] = {static_cast<uint8_t>(pic), static_cast<uint8_t>(pic >> 8)};
  if (!indexFile.seekSet(end - 2) || indexFile.write(b, 2) != 2 || !indexFile.seekSet(end)) {
    error = "index write";
    return false;
  }
  return true;
}

bool TypesetBook::finishIndex() {
  if (!flushIndex()) {
    return false;
  }
  const uint32_t count = nPages;
  if (!indexFile.seekSet(20) || indexFile.write(&count, 4) != 4 || !indexFile.sync()) {
    error = "index write";
    return false;
  }
  indexFile.probeContiguous();
  return true;
}

void TypesetBook::preparePicture(ts::Atom& atom) const {
  if (atom.kind != ts::AtomKind::Picture) {
    return;
  }
  const uint16_t raw = static_cast<uint16_t>(atom.cp > 0xFFFFu ? 0xFFFFu : atom.cp);
  const bool force = (raw & ts::kPictureForcePage) != 0;
  const uint16_t id = static_cast<uint16_t>(raw & ts::kPictureIdMask);
  atom.cp = id;
  atom.startEm = force ? 1 : 0;
  atom.tcyCount = 0;
  int w = 0;
  int h = 0;
  if (!force && id != 0 && ts::pictureSize(picturePath, id, &w, &h) && w > 0 && h > 0) {
    atom.tcy[0] = static_cast<uint32_t>(w);
    atom.tcy[1] = static_cast<uint32_t>(h);
    atom.tcyCount = 2;
  }
}

bool TypesetBook::layoutPage(const uint32_t pageIndex) {
  if (pageIndex >= nPages) {
    error = "page range";
    return false;
  }
  if (loadedPage == pageIndex && (loadedCount > 0 || loadedPicture != 0)) {
    return true;
  }
  uint32_t atomOff = 0;
  uint8_t pageMode = static_cast<uint8_t>(layoutOpt.mode);
  uint16_t picture = 0;
  if (!readPage(pageIndex, atomOff, pageMode, picture)) {
    error = "page range";
    return false;
  }
  if (picture != 0) {
    loadedCount = 0;
    loadedPicture = picture;
    loadedPage = pageIndex;
    return true;
  }
  loadedPicture = 0;
  const unsigned long tLay = millis();
  atoms.seek(atomOff);
  ts::LayoutOptions pageOpt = layoutOpt;
  pageOpt.mode = static_cast<ts::WritingMode>(pageMode);
  layouter.begin(pageOpt);
  ts::Atom atom{};
  bool complete = false;
  while (true) {
    const uint32_t atomPos = atoms.position();
    if (!atoms.next(atom)) {
      break;
    }
    preparePicture(atom);
    if (layouter.feed(atom, atomPos)) {
      complete = true;
      break;
    }
  }
  if (!complete) {
    layouter.finish();
  }
  loadedCount = layouter.pageGlyphCount();
  if (loadedCount > ts::PageLayouter::kMaxGlyphs) {
    loadedCount = ts::PageLayouter::kMaxGlyphs;
  }
  memcpy(loadedGlyphs, layouter.page(), sizeof(ts::GlyphRun) * loadedCount);
  loadedPage = pageIndex;
  const unsigned long layMs = millis() - tLay;

  const unsigned long tWarm = millis();
  uint16_t bodyIds[ts::PageLayouter::kMaxGlyphs];
  uint16_t nBodyIds = 0;
  uint16_t rubyIds[ts::PageLayouter::kMaxGlyphs];
  uint16_t nRubyIds = 0;
  uint16_t gIds[ts::PageLayouter::kMaxGlyphs];
  uint16_t nGids = 0;
  const bool haveGothic = gothic.loaded();
  for (uint16_t i = 0; i < loadedCount; ++i) {
    const ts::GlyphRun& g = loadedGlyphs[i];
    if (ts::runPicture(g)) {
      continue;
    }
    const bool vert = !ts::runRubyAbove(g);
    const bool useVert = vert && !ts::runRotate90(g);
    const bool useGothic = haveGothic && (g.flags & ts::kRunGothic) != 0;
    const bool tcyRun = ts::runTcy(g) && g.rubyCount > 1;
    if (!tcyRun) {
      if (useGothic) {
        uint16_t gid = gothic.glyphId(g.cp);
        if (gid != 0xFFFF && nGids < ts::PageLayouter::kMaxGlyphs) {
          if (useVert) gid = gothic.vertGlyphId(gid);
          gIds[nGids++] = gid;
        } else {
          uint16_t id = font.glyphId(g.cp);
          if (id != 0xFFFF && nBodyIds < ts::PageLayouter::kMaxGlyphs) {
            if (useVert) id = font.vertGlyphId(id);
            bodyIds[nBodyIds++] = id;
          }
        }
      } else {
        uint16_t id = font.glyphId(g.cp);
        if (id != 0xFFFF && nBodyIds < ts::PageLayouter::kMaxGlyphs) {
          if (useVert) id = font.vertGlyphId(id);
          bodyIds[nBodyIds++] = id;
        }
      }
    }
    if (tcyRun) {
      for (uint8_t r = 0; r < g.rubyCount; ++r) {
        if (useGothic) {
          uint16_t gid = gothic.glyphId(g.ruby[r]);
          if (gid != 0xFFFF && nGids < ts::PageLayouter::kMaxGlyphs) {
            gIds[nGids++] = gid;
            continue;
          }
        }
        uint16_t id = font.glyphId(g.ruby[r]);
        if (id != 0xFFFF && nBodyIds < ts::PageLayouter::kMaxGlyphs) {
          bodyIds[nBodyIds++] = id;
        }
      }
    } else {
      for (uint8_t r = 0; r < g.rubyCount && nRubyIds < ts::PageLayouter::kMaxGlyphs; ++r) {
        uint16_t rid = font.glyphId(g.ruby[r]);
        if (rid != 0xFFFF) {
          if (vert) rid = font.vertGlyphId(rid);
          rubyIds[nRubyIds++] = rid;
        }
      }
    }
  }
  if (nBodyIds > 0) {
    font.prewarm(bodyIds, nBodyIds, false);
  }
  if (nRubyIds > 0) {
    font.prewarm(rubyIds, nRubyIds, true);
  }
  if (nGids > 0) {
    gothic.prewarm(gIds, nGids, false);
  }
  LOG_INF("TS", "time layout %lums prewarm %lums glyphs=%u body=%u ruby=%u page=%lu", layMs, millis() - tWarm,
          loadedCount, nBodyIds, nRubyIds, static_cast<unsigned long>(pageIndex + 1));
  return true;
}

