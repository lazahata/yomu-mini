#include "screens/ReaderScreen.h"

#include <Gfx.h>
#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalTiltSensor.h>
#include <HalTime.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "app/BookCache.h"
#include "app/Power.h"
#include "app/ReadingFont.h"
#include "app/Settings.h"
#include "screens/ChapterSelectionScreen.h"
#include "ui/UiText.h"
#include "ui/fontIds.h"

namespace {
constexpr unsigned long kProgressSaveDelayMs = 1500;

void progressPath(char* out, size_t outSize, const char* bookPath) {
  snprintf(out, outSize, "%s/p_%08lx.bin", Settings::kDir, static_cast<unsigned long>(BookCache::key(bookPath)));
}
}  // namespace

ReaderScreen::ReaderScreen(Gfx& gfx, MappedInput& input, const char* path) : Screen("Reader", gfx, input) {
  snprintf(bookPath, sizeof(bookPath), "%s", path ? path : "");
}

uint32_t ReaderScreen::bookPageCount() const {
  switch (kind) {
    case BookKind::Ytc:
      return ytcBook ? ytcBook->pageCount() : 0;
    case BookKind::Typeset:
      return book ? book->pageCount() : 0;
  }
  return 0;
}

const char* ReaderScreen::bookTitle() const {
  switch (kind) {
    case BookKind::Ytc:
      return ytcBook ? ytcBook->title() : "";
    case BookKind::Typeset:
      return book ? book->title() : "";
  }
  return "";
}

const std::vector<ts::ChapterInfo>& ReaderScreen::bookChapters() {
  static const std::vector<ts::ChapterInfo> kEmpty;
  switch (kind) {
    case BookKind::Ytc:
      return ytcBook ? ytcBook->getChapters() : kEmpty;
    case BookKind::Typeset:
      return book ? book->getChapters() : kEmpty;
  }
  return kEmpty;
}

void ReaderScreen::clampPage() {
  switch (kind) {
    case BookKind::Ytc: {
      const uint32_t count = bookPageCount();
      if (count == 0) {
        page = 0;
      } else if (page >= count) {
        page = count - 1;
      }
      return;
    }
    case BookKind::Typeset: {
      if (!book || book->indexedSpan() == 0) {
        page = 0;
        return;
      }
      const uint32_t front = book->pagesBefore();
      const uint32_t end = front + book->indexedSpan();
      if (page >= end) {
        page = end - 1;
      }
      if (page < front) {
        page = front;
      }
      return;
    }
  }
}

uint32_t ReaderScreen::viewPage() const {
  switch (kind) {
    case BookKind::Ytc:
      return page;
    case BookKind::Typeset: {
      if (!book || book->indexedSpan() == 0) {
        return 0;
      }
      const uint32_t front = book->pagesBefore();
      if (page < front) {
        return 0;
      }
      const uint32_t local = page - front;
      if (local >= book->indexedSpan()) {
        return static_cast<uint32_t>(book->indexedSpan() - 1);
      }
      return local;
    }
  }
  return 0;
}

const char* ReaderScreen::bookError() const {
  switch (kind) {
    case BookKind::Ytc:
      if (ytcBook) {
        const char* err = ytcBook->lastError();
        if (err && err[0] != '\0') {
          return err;
        }
      }
      return openError;
    case BookKind::Typeset:
      if (book) {
        const char* err = book->lastError();
        if (err && err[0] != '\0') {
          return err;
        }
      }
      return openError;
  }
  return openError;
}

ReadFace* ReaderScreen::cjkFont() {
  if (!loaded || kind != BookKind::Typeset || !book) {
    return nullptr;
  }
  return book->cjkFont();
}

void ReaderScreen::loadProgress() {
  char p[64];
  progressPath(p, sizeof(p), bookPath);
  HalFile f;
  if (!Storage.openFileForRead("PRG", p, f)) {
    page = 0;
    resumeAtom = 0;
    LOG_INF("RDR", "No progress file, start at 0");
    return;
  }
  uint32_t saved = 0;
  if (f.read(&saved, sizeof(saved)) != static_cast<int>(sizeof(saved))) {
    page = 0;
    resumeAtom = 0;
    LOG_ERR("RDR", "Progress file %s unreadable", p);
    return;
  }
  page = saved;
  uint32_t atom = 0;
  if (f.read(&atom, sizeof(atom)) == static_cast<int>(sizeof(atom))) {
    resumeAtom = atom;
  } else {
    resumeAtom = 0;
  }
  LOG_INF("RDR", "Progress %s -> page %lu atom %lu", p, static_cast<unsigned long>(page),
          static_cast<unsigned long>(resumeAtom));
}

void ReaderScreen::saveProgress() const {
  Storage.ensureDirectoryExists(Settings::kDir);
  char p[64];
  progressPath(p, sizeof(p), bookPath);
  HalFile f;
  if (!Storage.openFileForWrite("PRG", p, f)) {
    LOG_ERR("PRG", "Could not write %s", p);
    return;
  }
  const uint32_t atom = (kind == BookKind::Typeset && book) ? book->atomForPage(page) : 0;
  f.write(&page, sizeof(page));
  f.write(&atom, sizeof(atom));
}

void ReaderScreen::flushProgress() {
  if (!loaded || !progressDirty) {
    return;
  }
  HalPowerManager::Lock powerLock;
  saveProgress();
  progressDirty = false;
}

bool ReaderScreen::tryOpen() {
  if (book) {
    book->close();
    book.reset();
  }
  if (ytcBook) {
    ytcBook->close();
    ytcBook.reset();
  }
  kind = YtcBook::hasExt(bookPath) ? BookKind::Ytc : BookKind::Typeset;
  pagesUntilFull = (kind == BookKind::Ytc) ? 1 : settings.refreshEveryNPages;
  lastTurnDir = 1;
  lastOpenProgressMs = 0;
  lastPaintMs = 0;
  painted = false;
  pageFailed = false;
  progressDirty = false;
  loadProgress();
  bool ok = false;
  switch (kind) {
    case BookKind::Ytc:
      // ~3.1 KB reader state; heap-allocated so ReaderScreen stays compact on the screen stack.
      ytcBook = makeUniqueNoThrow<YtcBook>();
      if (!ytcBook) {
        openError = "out of memory";
        LOG_ERR("RDR", "OOM: ytc (%lu B)", static_cast<unsigned long>(sizeof(YtcBook)));
      } else {
        ok = ytcBook->open(bookPath) == ytc::Error::Ok;
      }
      break;
    case BookKind::Typeset:
      book = makeUniqueNoThrow<TypesetBook>();
      if (!book) {
        openError = "out of memory";
        LOG_ERR("RDR", "OOM: typeset");
      } else {
        char fontPath[192];
        if (!ReadingFont::activePath(fontPath, sizeof(fontPath))) {
          fontPath[0] = '\0';
        }
        ok = book->open(bookPath, &ReaderScreen::onOpenProgress, this, fontPath[0] ? fontPath : nullptr, page,
                        resumeAtom, settings.fontFaceIndex, settings.fontEmPx, settings.topMarginPx);
      }
      break;
  }
  if (!ok) {
    LOG_ERR("RDR", "Failed to open %s: %s", bookPath, bookError());
    loaded = false;
    return false;
  }
  loaded = true;
  if (kind == BookKind::Typeset && book && book->openedPartial()) {
    page = book->showAt();
  } else if (page >= bookPageCount()) {
    LOG_INF("RDR", "Saved page %lu past end (%lu), clamping", static_cast<unsigned long>(page),
            static_cast<unsigned long>(bookPageCount()));
    page = bookPageCount() > 0 ? bookPageCount() - 1 : 0;
  }
  clampPage();
  if (strcmp(settings.lastBookPath, bookPath) != 0) {
    snprintf(settings.lastBookPath, sizeof(settings.lastBookPath), "%s", bookPath);
    settings.save();
  }
  LOG_INF("RDR", "Open %s page %lu/%lu '%s'", bookPath, static_cast<unsigned long>(page + 1),
          static_cast<unsigned long>(bookPageCount()), bookTitle());
  power::resetIdle();
  return true;
}

void ReaderScreen::onEnter() {
  Screen::onEnter();
  tryOpen();
  requestUpdate();
}

void ReaderScreen::onExit() {
  flushProgress();
  painted = false;
  if (book) {
    book->close();
    book.reset();
  }
  if (ytcBook) {
    ytcBook->close();
    ytcBook.reset();
  }
  halTiltSensor.clearPendingEvents();
  Screen::onExit();
}

void ReaderScreen::onResume() {
  pagesUntilFull = 1;
  painted = false;
  lastPaintMs = millis();
}

void ReaderScreen::onBeforeSleep() { flushProgress(); }

void ReaderScreen::loop() {
  if (!loaded) {
    (void)input.consumeReaderPageDelta();
    if (input.wasReleased(MappedInput::Button::Back)) {
      finish();
    } else if (input.wasReleased(MappedInput::Button::Confirm)) {
      tryOpen();
      requestUpdate();
    }
    return;
  }

  if (pageFailed) {
    if (input.wasReleased(MappedInput::Button::Back)) {
      finish();
      return;
    }
    if (input.wasReleased(MappedInput::Button::Confirm)) {
      pageFailed = false;
      requestUpdate();
      return;
    }
  } else if (input.wasReleased(MappedInput::Button::Back)) {
    finish();
    return;
  } else if (input.wasReleased(MappedInput::Button::Confirm)) {
    flushProgress();
    pagesUntilFull = 1;
    auto screen =
        makeUniqueNoThrow<ChapterSelectionScreen>(gfx, input, *this, bookChapters(), page, bookPageCount());
    if (!screen) {
      LOG_ERR("RDR", "OOM: chapters");
      return;
    }
    push(std::move(screen));
    return;
  }

  bool moved = false;
  const int delta = input.consumeReaderPageDelta();

  switch (kind) {
    case BookKind::Ytc: {
      if (delta > 0) {
        const uint32_t count = bookPageCount();
        const uint32_t maxForward = (count > 0 && page < count - 1) ? (count - 1) - page : 0;
        const uint32_t step = std::min(static_cast<uint32_t>(delta), maxForward);
        if (step > 0) {
          page += step;
          lastTurnDir = 1;
          moved = true;
        } else {
          LOG_DBG("RDR", "Already last page");
        }
      } else if (delta < 0) {
        const uint32_t step = std::min(static_cast<uint32_t>(-delta), page);
        if (step > 0) {
          page -= step;
          lastTurnDir = -1;
          moved = true;
        } else {
          LOG_DBG("RDR", "Already first page");
        }
      }
      break;
    }
    case BookKind::Typeset: {
      if (delta > 0) {
        const uint32_t count = bookPageCount();
        const uint32_t maxForward = (count > 0 && page < count - 1) ? (count - 1) - page : 0;
        const uint32_t step = std::min(static_cast<uint32_t>(delta), maxForward);
        if (step > 0) {
          const uint32_t target = page + step;
          const uint32_t front = book->pagesBefore();
          const uint32_t indexedEnd = front + book->indexedSpan();
          if (target < front || target >= indexedEnd) {
            const uint32_t atom = book->atomForPage(page);
            const uint32_t frontBefore = book->pagesBefore();
            lastOpenProgressMs = 0;
            if (book->ensureGlobal(target, &ReaderScreen::onOpenProgress, this)) {
              if (book->pagesBefore() != frontBefore) {
                const uint32_t here = book->globalForAtom(atom);
                page = here + step;
              } else {
                page = target;
              }
              clampPage();
              moved = true;
            }
          } else {
            page = target;
            moved = true;
          }
        } else {
          LOG_DBG("RDR", "Already last page");
        }
      } else if (delta < 0) {
        const bool atFront = page <= book->pagesBefore() && book->pagesBefore() > 0;
        const uint32_t step = std::min(static_cast<uint32_t>(-delta), page);
        if (step > 0 || atFront) {
          const uint32_t target = step > 0 && page >= step ? page - step : 0;
          const uint32_t front = book->pagesBefore();
          if (target < front) {
            const uint32_t atom = book->atomForPage(page);
            const uint32_t frontBefore = book->pagesBefore();
            lastOpenProgressMs = 0;
            if (book->ensureGlobal(target, &ReaderScreen::onOpenProgress, this)) {
              if (book->pagesBefore() != frontBefore) {
                const uint32_t here = book->globalForAtom(atom);
                page = here > step ? here - step : 0;
              } else {
                page = target;
              }
              clampPage();
              moved = true;
            }
          } else {
            page = target;
            moved = true;
          }
        } else {
          LOG_DBG("RDR", "Already first page");
        }
      }
      break;
    }
  }
  if (moved) {
    pageFailed = false;
    progressDirty = true;
    progressDirtyAt = millis();
    LOG_DBG("RDR", "Page %lu/%lu", static_cast<unsigned long>(page + 1), static_cast<unsigned long>(bookPageCount()));
    requestUpdate();
  } else {
    if (progressDirty && (millis() - progressDirtyAt) >= kProgressSaveDelayMs) {
      flushProgress();
    }
    if (kind == BookKind::Typeset && painted && input.queuedPageDelta() == 0 && !input.isAnyPressed() && book &&
        millis() - lastPaintMs >= 1500) {
      HalPowerManager::Lock powerLock;
      const WdtPollHook prevHook = setWdtPollHook(&MappedInput::pollBusyTaps);
      book->extendAhead(page, TypesetBook::kExtendAhead);
      setWdtPollHook(prevHook);
    }
  }
}

void ReaderScreen::showStatus(const char* title, const char* detail, const char* hint) {
  gfx.clear(false);
  gfx.drawCenteredText(FONT_UI_BOLD, gfx.height() / 2 - 28, title);
  if (detail && detail[0] != '\0') {
    gfx.drawCenteredText(FONT_UI, gfx.height() / 2 + 4, detail);
  }
  if (hint && hint[0] != '\0') {
    gfx.drawCenteredText(FONT_UI, gfx.height() / 2 + 36, hint);
  }
  gfx.present(HalDisplay::HALF_REFRESH);
  pagesUntilFull = 1;
}

void ReaderScreen::onOpenProgress(void* ctx, const uint16_t done, const uint16_t total) {
  static_cast<ReaderScreen*>(ctx)->showOpenProgress(done, total);
}

void ReaderScreen::showOpenProgress(const uint16_t done, const uint16_t total) {
  feedLoopWDT();
  yield();
  constexpr unsigned long kMinMs = 4000;
  const unsigned long now = millis();
  const bool first = lastOpenProgressMs == 0;
  const bool last = total > 0 && done >= total;
  if (!first && !last && now - lastOpenProgressMs < kMinMs) {
    return;
  }
  lastOpenProgressMs = now;

  gfx.clear(false);
  gfx.drawCenteredText(FONT_UI_BOLD, gfx.height() / 2 - 36, uiText::opening);
  const int barW = gfx.width() - 80;
  const int barH = 18;
  const int barX = 40;
  const int barY = gfx.height() / 2;
  gfx.fillRect(barX, barY, barW, barH, true);
  gfx.fillRect(barX + 2, barY + 2, barW - 4, barH - 4, false);
  if (total > 0 && done > 0) {
    uint32_t fill = (static_cast<uint32_t>(barW - 4) * done) / total;
    if (fill > static_cast<uint32_t>(barW - 4)) {
      fill = static_cast<uint32_t>(barW - 4);
    }
    if (fill > 0) {
      gfx.fillRect(barX + 2, barY + 2, static_cast<int>(fill), barH - 4, true);
    }
  }
  if (total > 0) {
    char line[24];
    snprintf(line, sizeof(line), "%u / %u", static_cast<unsigned>(done), static_cast<unsigned>(total));
    gfx.drawCenteredText(FONT_UI, barY + barH + 16, line);
  }
  gfx.present(first ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
}

void ReaderScreen::jumpToPage(const uint32_t targetPage) {
  if (!loaded || bookPageCount() == 0) {
    return;
  }
  uint32_t target = targetPage;
  if (target >= bookPageCount()) {
    target = bookPageCount() - 1;
  }
  if (kind == BookKind::Typeset && book) {
    const uint32_t front = book->pagesBefore();
    const uint32_t indexedEnd = front + book->indexedSpan();
    if (target < front || target >= indexedEnd) {
      lastOpenProgressMs = 0;
      if (!book->ensureGlobal(target, &ReaderScreen::onOpenProgress, this)) {
        LOG_ERR("RDR", "Page %lu not ready: %s", static_cast<unsigned long>(target + 1), bookError());
      }
    }
  }
  page = target;
  lastTurnDir = 1;
  pageFailed = false;
  clampPage();
  pagesUntilFull = 1;
  progressDirty = true;
  progressDirtyAt = millis();
  LOG_INF("RDR", "Jumped to page %lu/%lu", static_cast<unsigned long>(page + 1),
          static_cast<unsigned long>(bookPageCount()));
  requestUpdate();
}

void ReaderScreen::openChapter(const uint16_t chapterIndex) {
  if (!loaded || kind != BookKind::Typeset || !book) {
    return;
  }
  uint32_t target = 0;
  lastOpenProgressMs = 0;
  if (!book->ensureChapter(chapterIndex, target, &ReaderScreen::onOpenProgress, this)) {
    LOG_ERR("RDR", "Chapter %u not ready: %s", static_cast<unsigned>(chapterIndex), bookError());
    return;
  }
  page = target;
  pageFailed = false;
  clampPage();
  pagesUntilFull = 1;
  progressDirty = true;
  progressDirtyAt = millis();
  LOG_INF("RDR", "Chapter %u page %lu/%lu", static_cast<unsigned>(chapterIndex), static_cast<unsigned long>(page + 1),
          static_cast<unsigned long>(bookPageCount()));
  requestUpdate();
}

void ReaderScreen::prefetchNext(const uint32_t localPage) {
  const int queued = input.queuedPageDelta();
  switch (kind) {
    case BookKind::Ytc:
      if (ytcBook && queued >= -1 && queued <= 1) {
        const int dir = (queued != 0) ? queued : lastTurnDir;
        const WdtPollHook prevHook = setWdtPollHook(&MappedInput::pollBusyTaps);
        if (dir > 0 && page + 1 < ytcBook->pageCount()) {
          ytcBook->prefetchPage(page + 1, gfx.width(), gfx.height());
        } else if (dir < 0 && page > 0) {
          ytcBook->prefetchPage(page - 1, gfx.width(), gfx.height());
        }
        setWdtPollHook(prevHook);
      } else {
        LOG_DBG("RDR", "Skip prefetch (queued delta %d)", queued);
      }
      break;
    case BookKind::Typeset:
      // Skip prefetch when the user already queued a skip-ahead or back-turn
      // during the blit; loading N+1 would delay that jump.
      if (book && queued >= 0 && queued <= 1) {
        const WdtPollHook prevHook = setWdtPollHook(&MappedInput::pollBusyTaps);
        book->prefetchForward(localPage);
        setWdtPollHook(prevHook);
      } else {
        LOG_DBG("RDR", "Skip prefetch (queued delta %d)", queued);
      }
      break;
  }
}

void ReaderScreen::render() {
  if (!loaded) {
    painted = false;
    showStatus(uiText::couldNotOpenBook, uiText::error(bookError()), uiText::confirmRetry);
    return;
  }
  if (pageFailed) {
    painted = false;
    showStatus(uiText::couldNotReadFile, uiText::error(bookError()), uiText::confirmRetry);
    return;
  }

  const unsigned long blitStart = millis();
  const uint32_t local = viewPage();

  // Overlap next-page SD/layout/glyph prefetch while the panel drives its refresh.
  struct PrefetchCtx {
    ReaderScreen* self;
    uint32_t localPage;
    bool ran;
  };
  PrefetchCtx prefetchCtx{this, local, false};
  display.setBusyWaitWork(
      [](void* raw) {
        auto* ctx = static_cast<PrefetchCtx*>(raw);
        ctx->ran = true;
        ctx->self->prefetchNext(ctx->localPage);
      },
      &prefetchCtx);

  bool drew = false;
  switch (kind) {
    case BookKind::Ytc:
      drew = ytcBook && ytcBook->drawPage(gfx, page, pagesUntilFull, settings.refreshEveryNPages);
      break;
    case BookKind::Typeset:
      drew = book && book->drawPage(gfx, local, pagesUntilFull, settings.refreshEveryNPages);
      break;
  }
  display.setBusyWaitWork(nullptr, nullptr);
  if (!drew) {
    LOG_ERR("RDR", "Blit page %lu failed: %s", static_cast<unsigned long>(page), bookError());
    painted = false;
    pageFailed = true;
    showStatus(uiText::couldNotReadFile, uiText::error(bookError()), uiText::confirmRetry);
    return;
  }
  painted = true;
  const unsigned long blitMs = millis() - blitStart;
  LOG_DBG("RDR", "Blit page %lu/%lu %lums", static_cast<unsigned long>(page + 1),
          static_cast<unsigned long>(bookPageCount()), blitMs);
  if (power::tiltLocked()) {
    power::paintGyroOffMarker();
  }
  if (!prefetchCtx.ran) {
    prefetchNext(local);
  }
  lastPaintMs = millis();
}
