#include "app/Power.h"

#include <Gfx.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalTiltSensor.h>
#include <HalTime.h>
#include <Logging.h>
#include <Memory.h>
#include <TypesetBook.h>
#include <YtcBook.h>

#include <cstdio>

#include "app/BookCache.h"
#include "app/MappedInput.h"
#include "app/ReadingFont.h"
#include "app/SdLog.h"
#include "app/Settings.h"
#include "network/WifiManager.h"
#include "ui/ScreenManager.h"

extern Gfx gfx;

namespace {
unsigned long wakeHoldStart = 0;
bool hasWakeHold = false;
unsigned long lastActivity = 0;
bool wakePowerReleasePending = false;
bool powerReleasedSinceWake = false;
bool pendingPowerOff = false;
bool tiltLock = false;
constexpr unsigned long kShortPressMs = 800;
constexpr unsigned long kWakeSleepGuardMs = 2000;

bool powerHoldAllowed() {
  return powerReleasedSinceWake && (!hasWakeHold || (millis() - wakeHoldStart) >= kWakeSleepGuardMs);
}

bool isLongPowerHold(const HalGPIO& gpio) {
  return gpio.isPressed(HalGPIO::BTN_POWER) && gpio.getPowerButtonHeldTime() > kShortPressMs;
}

bool isLongPowerRelease(const HalGPIO& gpio) {
  return gpio.wasReleased(HalGPIO::BTN_POWER) && gpio.getPowerButtonHeldTime() > kShortPressMs;
}

bool wasNonPowerButtonEvent(const HalGPIO& gpio) {
  static constexpr uint8_t kOtherButtons[] = {
      HalGPIO::BTN_BACK,  HalGPIO::BTN_CONFIRM, HalGPIO::BTN_LEFT,
      HalGPIO::BTN_RIGHT, HalGPIO::BTN_UP,      HalGPIO::BTN_DOWN,
  };
  for (const uint8_t btn : kOtherButtons) {
    if (gpio.wasPressed(btn) || gpio.wasReleased(btn)) {
      return true;
    }
  }
  return false;
}

void paintDeepSleepWhite() {
  // Physical white regardless of night mode: inversion is applied on the
  // way to the panel, so turn it off before filling 0xFF.
  display.setInverted(false);
  display.clearScreen(0xFF);
  display.displayBuffer(HalDisplay::FULL_REFRESH);
}

int iosPtToPx(const int pt) {
  // iOS point: 1pt = 1/163 inch. X4 Classic 4.26" 800×480 ≈ 219 PPI.
  constexpr int kPpi = 219;
  return (pt * kPpi + 163 / 2) / 163;
}

void drawReaderCornerDots(const bool gyroOff, const bool powerOff) {
  const int dot = iosPtToPx(8);
  if (gyroOff) {
    gfx.fillRect(1, 1, dot, dot, true);
  }
  if (powerOff) {
    gfx.fillRect(gfx.width() - dot - 1, 1, dot, dot, true);
  }
}

void paintReaderCornerDots(const bool gyroOff, const bool powerOff) {
  drawReaderCornerDots(gyroOff, powerOff);
  gfx.present(HalDisplay::FAST_REFRESH);
}

void loadSavedProgress(const char* bookPath, uint32_t& pageOut, uint32_t& atomOut) {
  pageOut = 0;
  atomOut = 0;
  char p[64];
  snprintf(p, sizeof(p), "%s/p_%08lx.bin", Settings::kDir, static_cast<unsigned long>(BookCache::key(bookPath)));
  HalFile f;
  if (!Storage.openFileForRead("PRG", p, f)) {
    return;
  }
  uint32_t saved = 0;
  if (f.read(&saved, sizeof(saved)) != static_cast<int>(sizeof(saved))) {
    return;
  }
  pageOut = saved;
  uint32_t atom = 0;
  if (f.read(&atom, sizeof(atom)) == static_cast<int>(sizeof(atom))) {
    atomOut = atom;
  }
}

bool paintLastReadingPage() {
  if (!Storage.ready() || settings.lastBookPath[0] == '\0' || !Storage.exists(settings.lastBookPath)) {
    return false;
  }

  uint32_t savedPage = 0;
  uint32_t savedAtom = 0;
  loadSavedProgress(settings.lastBookPath, savedPage, savedAtom);

  if (YtcBook::hasExt(settings.lastBookPath)) {
    auto book = makeUniqueNoThrow<YtcBook>();
    if (!book) {
      LOG_ERR("SLP", "OOM opening sleep YTC");
      return false;
    }
    if (book->open(settings.lastBookPath) != ytc::Error::Ok) {
      LOG_ERR("SLP", "Sleep YTC open failed: %s", book->lastError());
      return false;
    }
    uint32_t page = savedPage;
    if (page >= book->pageCount()) {
      page = book->pageCount() > 0 ? book->pageCount() - 1 : 0;
    }
    if (!book->blitPage(gfx, page)) {
      LOG_ERR("SLP", "Sleep YTC page %lu blit failed: %s", static_cast<unsigned long>(page), book->lastError());
      return false;
    }
    drawReaderCornerDots(false, true);
    feedLoopWDT();
    gfx.present(HalDisplay::HALF_REFRESH);
    return true;
  }

  if (!TypesetBook::hasBookExt(settings.lastBookPath)) {
    return false;
  }
  // Only render a reflowable book on sleep when its atom cache and font are
  // already present, so powering off never triggers a multi-second cold ingest.
  char atomCache[64];
  snprintf(atomCache, sizeof(atomCache), "%s/a_%08lx.bin", Settings::kDir,
           static_cast<unsigned long>(BookCache::key(settings.lastBookPath)));
  char fontPath[192];
  if (!Storage.exists(atomCache) || !ReadingFont::activePath(fontPath, sizeof(fontPath))) {
    return false;
  }
  auto book = makeUniqueNoThrow<TypesetBook>();
  if (!book) {
    LOG_ERR("SLP", "OOM opening sleep book");
    return false;
  }
  if (!book->open(settings.lastBookPath, nullptr, nullptr, fontPath, savedPage, savedAtom, settings.fontFaceIndex,
                  settings.fontEmPx, settings.topMarginPx)) {
    LOG_ERR("SLP", "Sleep book open failed: %s", book->lastError());
    return false;
  }
  uint32_t page = book->openedPartial() ? book->showAt() : savedPage;
  const uint32_t front = book->pagesBefore();
  const uint32_t span = book->indexedSpan();
  if (span == 0) {
    return false;
  }
  uint32_t local = page >= front ? page - front : 0;
  if (local >= span) {
    local = span - 1;
  }
  if (!book->blitPage(gfx, local)) {
    LOG_ERR("SLP", "Sleep book page %lu blit failed: %s", static_cast<unsigned long>(local), book->lastError());
    return false;
  }
  drawReaderCornerDots(false, true);
  feedLoopWDT();
  gfx.present(HalDisplay::HALF_REFRESH);
  return true;
}

void enterDeepSleep(HalGPIO& gpio) {
  // Sleep prep (panel refresh, GPIO13 latch) must not run at the 10 MHz idle clock.
  HalPowerManager::Lock powerLock;
  screenManager.flushBeforeSleep();
  wifiManager.shutdown();
  feedLoopWDT();
  if (screenManager.isShowingReaderPage()) {
    paintReaderCornerDots(tiltLock, true);
  } else if (!paintLastReadingPage()) {
    paintDeepSleepWhite();
  }
  halTiltSensor.deepSleep();
  display.deepSleep();
  sdlog::flush();
  powerManager.startDeepSleep(gpio);
}

void setTiltLock(const bool on) {
  if (tiltLock == on) {
    return;
  }
  tiltLock = on;
  if (on) {
    halTiltSensor.deepSleep();
    LOG_INF("SLP", "Gyro lock on");
    if (screenManager.isShowingReaderPage()) {
      paintReaderCornerDots(true, false);
    }
  } else {
    LOG_INF("SLP", "Gyro lock off");
    if (screenManager.isReader()) {
      screenManager.requestUpdate();
    }
  }
}
}  // namespace

void power::noteWakeHold() {
  wakePowerReleasePending = true;
  powerReleasedSinceWake = false;
  pendingPowerOff = false;
  wakeHoldStart = millis();
  hasWakeHold = true;
  lastActivity = wakeHoldStart;
  LOG_DBG("SLP", "Wake hold, sleep allowed in 2s");
}

bool power::consumeWakeRelease(HalGPIO& gpio) {
  if (wakePowerReleasePending && !gpio.isPressed(HalGPIO::BTN_POWER)) {
    wakePowerReleasePending = false;
    powerReleasedSinceWake = true;
    pendingPowerOff = false;
    return true;
  }
  return false;
}

void power::noteUserActivity(HalGPIO& gpio) {
  if (gpio.wasAnyPressed() || gpio.wasAnyReleased() || halTiltSensor.hadActivity()) {
    lastActivity = millis();
    powerManager.setPowerSaving(false);
  }
  if (!gpio.isPressed(HalGPIO::BTN_POWER)) {
    powerReleasedSinceWake = true;
  }
}

void power::resetIdle() {
  lastActivity = millis();
  powerManager.setPowerSaving(false);
}

void power::pollForHold(HalGPIO& gpio) {
  if (powerHoldAllowed() && isLongPowerHold(gpio)) {
    pendingPowerOff = true;
  }
}

bool power::maybeSleep(HalGPIO& gpio, const Settings& settings) {
  if (lastActivity == 0) {
    lastActivity = millis();
  }
  // blockSleep() only gates the idle timer (file transfer, firmware flash).
  if (powerHoldAllowed() && (pendingPowerOff || isLongPowerHold(gpio) || isLongPowerRelease(gpio))) {
    pendingPowerOff = false;
    LOG_INF("SLP", "Power hold, sleeping");
    enterDeepSleep(gpio);
    return true;
  }

  if (screenManager.blocksSleep()) {
    return false;
  }

  const unsigned long idleMs = millis() - lastActivity;
  const unsigned long trueMs = settings.trueSleepTimeoutMs();
  if (trueMs > 0 && idleMs >= trueMs) {
    LOG_INF("SLP", "Idle timeout, deep sleep");
    enterDeepSleep(gpio);
    return true;
  }
  const unsigned long gyroMs = settings.gyroAutoOffTimeoutMs();
  if (gyroMs > 0 && !tiltLock && settings.tiltPageTurn && halTiltSensor.isAvailable() && idleMs >= gyroMs) {
    LOG_INF("SLP", "Idle timeout, gyro lock");
    setTiltLock(true);
  }
  return false;
}

bool power::tiltLocked() { return tiltLock; }

void power::paintGyroOffMarker() { paintReaderCornerDots(true, false); }

bool power::maybeToggleTiltLock(HalGPIO& gpio) {
  // The wake-hold release (finger still down right after waking from deep
  // sleep) must not also toggle the gyro lock.
  if (wakePowerReleasePending) {
    return false;
  }

  if (gpio.wasReleased(HalGPIO::BTN_POWER) && gpio.getPowerButtonHeldTime() <= kShortPressMs) {
    setTiltLock(!tiltLock);
    return true;
  }

  if (tiltLock && wasNonPowerButtonEvent(gpio)) {
    setTiltLock(false);
  }
  return false;
}

void power::idleDelay() {
  if (MappedInput::hasPendingInput()) {
    yield();
    return;
  }
  // The idle power-saving delay only matters on the reader screen, where the
  // device typically sits for long stretches between button presses. Other
  // screens (home, settings, browser, file transfer) are short, active
  // interactions and shouldn't be throttled — the idle sleep timeout in
  // maybeSleep() still applies regardless.
  if (!screenManager.isReader()) {
    delay(1);
    return;
  }
  const bool tiltActive = settings.tiltPageTurn != 0 && !tiltLock && halTiltSensor.isAvailable();
  if (millis() - lastActivity >= HalPowerManager::IDLE_POWER_SAVING_MS) {
    if (!tiltActive) {
      powerManager.setPowerSaving(true);
      delay(50);
    } else {
      delay(10);
    }
  } else {
    delay(10);
  }
}
