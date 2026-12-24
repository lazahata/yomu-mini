#include "app/Settings.h"

#include <HalStorage.h>
#include <Logging.h>

#include <cstddef>

Settings settings;

namespace {
size_t minBytesForVersion(const uint16_t ver) {
  switch (ver) {
    case 3:
      return offsetof(Settings, lastBookPath) + sizeof(Settings::lastBookPath);
    case 4:
      return offsetof(Settings, trueSleepMinutes) + sizeof(Settings::trueSleepMinutes);
    case 5:
      return offsetof(Settings, clockHasBeenSynced) + sizeof(Settings::clockHasBeenSynced);
    case 6:
      return offsetof(Settings, clockUtcOffsetQ) + sizeof(Settings::clockUtcOffsetQ);
    case 7:
      return offsetof(Settings, ntpSyncMonth) + sizeof(Settings::ntpSyncMonth);
    case 8:
      return offsetof(Settings, fontFile) + sizeof(Settings::fontFile);
    case 9:
      return offsetof(Settings, reservedLanguage) + sizeof(Settings::reservedLanguage);
    case 10:
      return offsetof(Settings, fontFaceIndex) + sizeof(Settings::fontFaceIndex);
    case Settings::VERSION:
      return sizeof(Settings);
    default:
      return sizeof(Settings);
  }
}
}  // namespace

void Settings::load() {
  Settings loaded{};
  HalFile f;
  if (!Storage.openFileForRead("SET", kPath, f)) {
    if (Storage.openFileForRead("SET", kBakPath, f)) {
      LOG_INF("SET", "Recovering settings from %s", kBakPath);
    } else if (Storage.openFileForRead("SET", kTmpPath, f)) {
      LOG_INF("SET", "Recovering settings from %s", kTmpPath);
    } else {
      LOG_INF("SET", "No settings file, using defaults");
      return;
    }
  }
  const int got = f.read(reinterpret_cast<uint8_t*>(&loaded), sizeof(loaded));
  constexpr int kHeaderBytes = static_cast<int>(offsetof(Settings, version) + sizeof(loaded.version));
  if (got < kHeaderBytes || loaded.magic != MAGIC || loaded.version < kMinVersion || loaded.version > VERSION) {
    LOG_ERR("SET", "Ignoring settings file (got=%d magic=0x%08lX ver=%u, need %u/0x%08lX/%u-%u)", got,
            static_cast<unsigned long>(loaded.magic), loaded.version, static_cast<unsigned>(sizeof(loaded)),
            static_cast<unsigned long>(MAGIC), kMinVersion, VERSION);
    return;
  }
  const size_t minBytes = minBytesForVersion(loaded.version);
  if (static_cast<size_t>(got) < minBytes) {
    LOG_ERR("SET", "Truncated settings file (got=%d ver=%u, need >=%u)", got, loaded.version,
            static_cast<unsigned>(minBytes));
    return;
  }
  if (loaded.version < 4) {
    loaded.trueSleepMinutes = 0;
  }
  if (loaded.version < 5) {
    loaded.clockHasBeenSynced = 0;
  }
  if (loaded.version < 6) {
    loaded.clockUtcOffsetQ = 48;
  }
  if (loaded.version < 7) {
    loaded.ntpSyncYear = 0;
    loaded.ntpSyncMonth = 0;
  }
  if (loaded.version < 8) {
    loaded.fontFile[0] = '\0';
  }
  if (loaded.version < 9) {
    loaded.reservedLanguage = 0;
  }
  if (loaded.version < 10) {
    loaded.fontFaceIndex = 0;
  }
  if (loaded.version < 11) {
    loaded.fontEmPx = kFontEmDefault;
    loaded.topMarginPx = kMarginDefault;
  }
  loaded.version = VERSION;
  *this = loaded;
  lastBookPath[sizeof(lastBookPath) - 1] = '\0';
  fontFile[sizeof(fontFile) - 1] = '\0';
  if (gyroAutoOffSeconds != 0 && gyroAutoOffSeconds != 30 && gyroAutoOffSeconds != 45 &&
      gyroAutoOffSeconds != 60) {
    gyroAutoOffSeconds = 60;
  }
  if (refreshEveryNPages != 1 && refreshEveryNPages != 5 && refreshEveryNPages != 10 && refreshEveryNPages != 15 &&
      refreshEveryNPages != 20) {
    refreshEveryNPages = 5;
  }
  nightMode = nightMode ? 1 : 0;
  tiltPageTurn = tiltPageTurn ? 1 : 0;
  if (trueSleepMinutes != kSleepNone && trueSleepMinutes != kSleep5Min && trueSleepMinutes != kSleep10Min &&
      trueSleepMinutes != kSleep15Min) {
    trueSleepMinutes = kSleep15Min;
  }
  if (clockHasBeenSynced > kClockTzManual) {
    clockHasBeenSynced = kClockTzUnset;
  }
  if (clockUtcOffsetQ > kUtcOffsetMax) {
    clockUtcOffsetQ = 48;
  }
  if (fontEmPx < kFontEmMin || fontEmPx > kFontEmMax || ((fontEmPx - kFontEmMin) % kFontEmStep) != 0) {
    fontEmPx = kFontEmDefault;
  }
  if (topMarginPx < kMarginMin || topMarginPx > kMarginMax || ((topMarginPx - kMarginMin) % kMarginStep) != 0) {
    topMarginPx = kMarginDefault;
  }
  LOG_INF("SET",
          "Loaded gyroOff=%u sec sleep=%u refresh=%u night=%u tilt=%u clock=%u tzq=%u font='%s'#%u em=%u margin=%u last='%s'",
          gyroAutoOffSeconds, trueSleepMinutes, refreshEveryNPages, nightMode, tiltPageTurn, clockHasBeenSynced,
          clockUtcOffsetQ, fontFile, fontFaceIndex, fontEmPx, topMarginPx, lastBookPath);
}

void Settings::save() const {
  Storage.ensureDirectoryExists(kDir);
  HalFile f;
  if (!Storage.openFileForWrite("SET", kTmpPath, f)) {
    LOG_ERR("SET", "Could not write %s", kTmpPath);
    return;
  }
  const size_t n = f.write(this, sizeof(*this));
  const bool synced = (n == sizeof(*this)) && f.sync();
  f.close();
  if (n != sizeof(*this)) {
    LOG_ERR("SET", "Short settings write (%u of %u)", static_cast<unsigned>(n), static_cast<unsigned>(sizeof(*this)));
    Storage.remove(kTmpPath);
    return;
  }
  if (!synced) {
    LOG_ERR("SET", "Could not sync %s", kTmpPath);
    Storage.remove(kTmpPath);
    return;
  }
  bool backedUp = false;
  if (Storage.exists(kPath)) {
    Storage.remove(kBakPath);
    if (Storage.rename(kPath, kBakPath)) {
      backedUp = true;
    } else if (!Storage.remove(kPath)) {
      LOG_ERR("SET", "Could not replace %s", kPath);
      Storage.remove(kTmpPath);
      return;
    }
  }
  if (!Storage.rename(kTmpPath, kPath)) {
    LOG_ERR("SET", "Could not rename %s -> %s", kTmpPath, kPath);
    Storage.remove(kTmpPath);
    if (backedUp) {
      Storage.rename(kBakPath, kPath);
    }
    return;
  }
  if (backedUp) {
    Storage.remove(kBakPath);
  }
  LOG_DBG("SET", "Saved gyroOff=%u sleep=%u refresh=%u night=%u tilt=%u last='%s'", gyroAutoOffSeconds,
          trueSleepMinutes, refreshEveryNPages, nightMode, tiltPageTurn, lastBookPath);
}

namespace {
unsigned long minutesToMs(const uint8_t minutes) {
  if (minutes == 0) {
    return 0;
  }
  return static_cast<unsigned long>(minutes) * 60UL * 1000UL;
}
}  // namespace

unsigned long Settings::gyroAutoOffTimeoutMs() const {
  if (gyroAutoOffSeconds == 0) {
    return 0;
  }
  return static_cast<unsigned long>(gyroAutoOffSeconds) * 1000UL;
}

unsigned long Settings::trueSleepTimeoutMs() const { return minutesToMs(trueSleepMinutes); }
