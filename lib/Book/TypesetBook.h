#pragma once

#include <ReadFace.h>

#include <cstdint>
#include <vector>

#include "AtomFile.h"
#include "ChapterInfo.h"
#include "Epub.h"
#include "Layout.h"
#include "Mobi.h"

class Gfx;

// Japanese reader: EPUB, MOBI/AZW3, or UTF-8 text → em-grid blit.
class TypesetBook {
 public:
  TypesetBook() = default;
  ~TypesetBook() { close(); }

  // `resumePage` / `resumeAtom` are the saved reading position. A cold open
  // ingests and lays out only the opening chapter; a resume lays out the chapter
  // that contains `resumeAtom` and leaves the rest for extendAhead().
  bool open(const char* path, ts::EpubBook::ProgressFn progress = nullptr, void* progressCtx = nullptr,
            const char* fontPath = nullptr, uint32_t resumePage = 0, uint32_t resumeAtom = 0, int faceIndex = 0,
            uint8_t emPx = ReadFace::kEmPx, uint8_t marginPx = 0);
  void close();

  // Exact once the book is fully indexed. Until then, an estimate from the
  // atoms and spine items already seen, never below the pages that exist.
  uint32_t pageCount() const;
  uint32_t indexedSpan() const { return nPages; }
  uint32_t pagesBefore() const { return frontPages; }
  bool buildFinished() const { return ingestDone && coversEnd && originAtom <= 4; }
  // Global page open() can paint. Meaningful when openedPartial() is true.
  uint32_t showAt() const { return showPage; }
  bool openedPartial() const { return partialOpen; }
  uint32_t atomForPage(uint32_t globalPage) const;
  uint32_t globalForAtom(uint32_t atom) const;
  // Pages kept indexed ahead of the current page so turning forward never
  // stalls immediately after open or on a fresh page.
  static constexpr uint16_t kExtendAhead = 3;

  // Lay out a few pages past `globalPage`, ingesting the next spine item when
  // the atom prefix runs out. One idle tick.
  bool extendAhead(uint32_t globalPage, uint16_t ahead);
  bool ensureGlobal(uint32_t globalPage, ts::EpubBook::ProgressFn progress = nullptr, void* progressCtx = nullptr);
  bool ensureChapter(uint16_t chapterIndex, uint32_t& globalPage, ts::EpubBook::ProgressFn progress = nullptr,
                     void* progressCtx = nullptr);
  const char* title() const { return bookTitle; }
  const char* lastError() const { return error; }

  // Recomputes page ranges for chapters whose atoms are already indexed.
  const std::vector<ts::ChapterInfo>& getChapters();
  ReadFace* cjkFont() { return font.loaded() ? &font : nullptr; }

  bool blitPage(Gfx& gfx, uint32_t pageIndex);
  bool drawPage(Gfx& gfx, uint32_t pageIndex, int& pagesUntilFullRefresh, int refreshFrequency);
  void prefetchForward(uint32_t fromPageIndex);

  static bool hasBookExt(const char* path);

 private:
  // TID9 is a finished index: 24-byte header, then 7-byte records.
  // TIDB keeps that header and adds a 24-byte tail (with 32-bit frontPages) so
  // a chapter window can resume. Records then start at byte 48. Promotion back
  // to TID9 only happens for a complete prefix that starts at the first atom.
  // Format version TID9/TIDB (7-byte records) invalidates older partial indexes.
  static constexpr uint32_t kIndexMagic = 0x39444954u;
  static constexpr uint32_t kIndexPartial = 0x42444954u;
  static constexpr uint32_t kIndexPayload = 24;
  static constexpr uint32_t kPartialPayload = 48;
  static constexpr uint32_t kFlagIngest = 1u;
  static constexpr uint32_t kFlagCovers = 2u;
  static constexpr uint32_t kFlagPending = 4u;
  static constexpr uint32_t kFlagFrozen = 8u;
  static constexpr uint32_t kCursorMagic = 0x314E5053u;
  static constexpr uint32_t kMaxPages = 250000u;
  static constexpr uint16_t kMaxChapters = 2048;
  static constexpr const char* kWorkIndex = "/.yomu/work.idx";

  char filepath[256]{};
  char bookTitle[128]{};
  char atomPath[64]{};
  char picturePath[64]{};
  const char* error = "not open";
  ReadFace font;
  ReadFace gothic;
  ts::AtomReader atoms;
  ts::PageLayouter layouter;
  ts::LayoutOptions layoutOpt{};
  // Page records stay on the index file. A seven-volume book is tens of thousands
  // of pages, and holding the three tables in RAM aborts in operator new.
  mutable HalFile indexFile;
  uint32_t nPages = 0;
  uint8_t indexBuf[504]{};
  uint16_t indexBufN = 0;
  std::vector<ts::ChapterInfo> chapters;
  struct ChapterMark {
    uint32_t atomOff = 0xFFFFFFFFu;
    uint16_t spine = 0xFFFFu;
    char name[80]{};
  };
  std::vector<ChapterMark> chapterMarks;
  uint32_t sourceSize = 0;
  uint32_t bookSrcSize = 0;
  bool opened = false;
  bool atomsLive = false;
  bool ingestDone = false;
  bool coversEnd = false;
  bool pendingPage = false;
  bool frontFrozen = false;
  bool extendFailed = false;
  bool partialOpen = false;
  bool cursorOk = false;
  uint16_t indexBase = 24;
  uint16_t nextSpine = 0;
  uint16_t spineCount = 0;
  uint16_t originSpine = 0;
  // Writing mode to use when the next page record has not been started.
  uint16_t runMode = 0;
  uint32_t frontPages = 0;
  uint32_t originAtom = 4;
  uint32_t indexedAtom = 4;
  uint32_t atomBytes = 0;
  uint32_t showPage = 0;
  uint32_t loadedPage = 0xFFFFFFFFu;
  ts::GlyphRun loadedGlyphs[ts::PageLayouter::kMaxGlyphs]{};
  uint16_t loadedCount = 0;
  uint16_t loadedPicture = 0;
  uint8_t* pictureBits = nullptr;  // borrowed ScratchHeap page, valid only while painting
  uint16_t scratchPic = 0;         // id currently in pictureBits, including an inline crop

  bool loadFont(const char* fontPath, int faceIndex, uint8_t emPx);
  void loadGothic(const char* primaryPath, uint8_t emPx);
  void releaseFaceMaps();
  void releaseFaceFile();
  bool reopenFaceFile();
  bool reopenFaceMaps();
  enum class IndexStep { Ok, NeedAtoms, Done, Error };

  static bool endsWithI(const char* name, const char* ext);
  static bool isPalmBook(const char* path);
  static uint32_t fileSizeOf(const char* path);

  bool ingestTxt();
  bool ingestSlice(uint16_t maxSpines, ts::EpubBook::ProgressFn progress, void* progressCtx);
  bool loadIndex();
  bool beginRange(uint32_t origin, uint16_t spine);
  IndexStep indexMore(uint32_t budget, uint32_t stopAtom);
  bool indexUntil(uint32_t target, ts::EpubBook::ProgressFn progress, void* progressCtx, uint16_t minAhead = 0);
  bool prependOne();
  bool suspendIndex();
  bool promoteIndex();
  bool writePartialHeader();
  bool pageCovers(uint32_t atom) const;
  void freezeFront();
  void mergeToc(const ts::EpubBook& epub);
  void mergeToc(const ts::MobiBook& mobi);
  bool loadCursor();
  bool saveCursor() const;
  void cursorPath(char* out, size_t outSize) const;
  bool peekAtom(uint32_t globalPage, uint32_t& atom) const;
  void dropPartialCache();
  bool reopenAtoms();
  bool reopenIndex();
  uint32_t localOf(uint32_t globalPage) const;
  bool finishIndex();
  bool flushIndex();
  bool appendPage(uint32_t off, uint8_t mode, uint16_t pic);
  bool setLastPicture(uint16_t pic);
  bool readPage(uint32_t index, uint32_t& off, uint8_t& mode, uint16_t& pic) const;
  bool atomCacheFresh() const;
  // Fill in-memory picture size before feed. The atom file stores only the id.
  void preparePicture(ts::Atom& atom) const;
  bool layoutPage(uint32_t pageIndex);
  void paint(Gfx& gfx);
  void logPaintedGlyphs(Gfx& gfx, uint32_t pageIndex) const;
  void indexPath(char* out, size_t outSize) const;
  void chapterPath(char* out, size_t outSize) const;
  bool saveChapterSidecar() const;
  bool loadChapterSidecar();
  void applyChapters();
};
