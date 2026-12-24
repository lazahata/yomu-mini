#pragma once

#include <TypesetBook.h>
#include <YtcBook.h>

#include <memory>
#include <vector>

#include "ui/Screen.h"

class ReaderScreen final : public Screen {
  enum class BookKind : uint8_t { Typeset, Ytc };

  char bookPath[256]{};
  BookKind kind = BookKind::Typeset;
  // Heap-allocated: TypesetBook holds ~36 KB of glyph-run arrays, and
  // BrowserScreen is still alive when the reader opens. Only one is active.
  std::unique_ptr<TypesetBook> book;
  std::unique_ptr<YtcBook> ytcBook;
  uint32_t page = 0;
  uint32_t resumeAtom = 0;
  int pagesUntilFull = 0;
  int lastTurnDir = 1;
  bool loaded = false;
  bool painted = false;
  bool pageFailed = false;
  bool progressDirty = false;
  unsigned long progressDirtyAt = 0;
  const char* openError = "out of memory";

  unsigned long lastOpenProgressMs = 0;
  unsigned long lastPaintMs = 0;

  bool tryOpen();
  void loadProgress();
  void saveProgress() const;
  void flushProgress();
  void prefetchNext(uint32_t localPage);
  void clampPage();
  uint32_t viewPage() const;
  void showStatus(const char* title, const char* detail = nullptr, const char* hint = nullptr);
  void showOpenProgress(uint16_t done, uint16_t total);
  static void onOpenProgress(void* ctx, uint16_t done, uint16_t total);
  uint32_t bookPageCount() const;
  const char* bookTitle() const;
  const char* bookError() const;
  const std::vector<ts::ChapterInfo>& bookChapters();

 public:
  ReaderScreen(Gfx& gfx, MappedInput& input, const char* path);
  void onEnter() override;
  void onExit() override;
  void onResume() override;
  void onBeforeSleep() override;
  void loop() override;
  void render() override;
  bool isReader() const override { return true; }
  bool isShowingReaderPage() const override { return loaded && !pageFailed && painted; }

  void jumpToPage(uint32_t targetPage);
  void openChapter(uint16_t chapterIndex);
  ReadFace* cjkFont();
};
