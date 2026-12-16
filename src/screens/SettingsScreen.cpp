#include "screens/SettingsScreen.h"

#include <Gfx.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <HalTiltSensor.h>
#include <Logging.h>
#include <Memory.h>

#include <cstdio>

#include "app/BookCache.h"
#include "app/Settings.h"
#include "ui/UiList.h"
#include "ui/UiText.h"
#include "ui/fontIds.h"
#include "screens/FontsScreen.h"

#ifndef YOMU_VERSION
#define YOMU_VERSION "dev"
#endif

namespace {
// Tilt page-turn is offered when the QMI8658 IMU answers.
bool hasTilt() { return halTiltSensor.isAvailable(); }
constexpr int kSleep = 0;
constexpr int kRefresh = 1;
constexpr int kNight = 2;
constexpr int kFont = 3;
constexpr int kFontSize = 4;
constexpr int kMargin = 5;
int itemCount() { return hasTilt() ? 11 : 9; }
int tiltIndex() { return 6; }
int gyroIndex() { return 7; }
int cacheIndex() { return hasTilt() ? 8 : 6; }
int firmwareIndex() { return hasTilt() ? 9 : 7; }

void bumpFontEm() {
  switch (settings.fontEmPx) {
    case 34:
      settings.fontEmPx = 37;
      break;
    case 37:
      settings.fontEmPx = 40;
      break;
    case 40:
      settings.fontEmPx = 44;
      break;
    case 44:
      settings.fontEmPx = 48;
      break;
    default:
      settings.fontEmPx = 34;
      break;
  }
}

void bumpMargin() {
  switch (settings.topMarginPx) {
    case 0:
      settings.topMarginPx = 16;
      break;
    case 16:
      settings.topMarginPx = 32;
      break;
    default:
      settings.topMarginPx = 0;
      break;
  }
}

void formatTrueSleep(char* out, size_t outSize) {
  if (settings.trueSleepMinutes == Settings::kSleepNone) {
    snprintf(out, outSize, "%s", uiText::powerOffNone);
  } else {
    snprintf(out, outSize, uiText::powerOffMin, settings.trueSleepMinutes);
  }
}

void formatGyroAutoOff(char* out, size_t outSize) {
  if (settings.gyroAutoOffSeconds == 0) {
    snprintf(out, outSize, "%s", uiText::gyroAutoOffNone);
  } else {
    snprintf(out, outSize, uiText::gyroAutoOffSec, settings.gyroAutoOffSeconds);
  }
}

void bumpGyroAutoOff() {
  switch (settings.gyroAutoOffSeconds) {
    case 0:
      settings.gyroAutoOffSeconds = 30;
      break;
    case 30:
      settings.gyroAutoOffSeconds = 45;
      break;
    case 45:
      settings.gyroAutoOffSeconds = 60;
      break;
    default:
      settings.gyroAutoOffSeconds = 0;
      break;
  }
}

void bumpTrueSleep() {
  switch (settings.trueSleepMinutes) {
    case Settings::kSleepNone:
      settings.trueSleepMinutes = Settings::kSleep5Min;
      break;
    case Settings::kSleep5Min:
      settings.trueSleepMinutes = Settings::kSleep10Min;
      break;
    case Settings::kSleep10Min:
      settings.trueSleepMinutes = Settings::kSleep15Min;
      break;
    default:
      settings.trueSleepMinutes = Settings::kSleepNone;
      break;
  }
}

char refreshBuf[48];

const char* refreshLabel() {
  if (settings.refreshEveryNPages == 1) {
    return uiText::refreshEveryPage;
  }
  snprintf(refreshBuf, sizeof(refreshBuf), uiText::refreshEveryN, settings.refreshEveryNPages);
  return refreshBuf;
}

void bumpRefresh() {
  switch (settings.refreshEveryNPages) {
    case 1:
      settings.refreshEveryNPages = 5;
      break;
    case 5:
      settings.refreshEveryNPages = 10;
      break;
    case 10:
      settings.refreshEveryNPages = 15;
      break;
    case 15:
      settings.refreshEveryNPages = 20;
      break;
    default:
      settings.refreshEveryNPages = 1;
      break;
  }
}
}  // namespace

void SettingsScreen::loop() {
  if (input.wasReleased(MappedInput::Button::Back)) {
    settings.save();
    finish();
    return;
  }
  uint8_t hour = 0;
  uint8_t minute = 0;
  if (halClock.getLocalTime(hour, minute, settings.clockUtcOffsetQ) && minute != shownMinute) {
    requestUpdate();
  }
  if (ui::applyDelta(index, input.consumeNavigationDelta(), itemCount())) {
    cacheArmed = false;
    requestUpdate();
  } else if (input.wasReleased(MappedInput::Button::Confirm)) {
    if (index == kSleep) {
      bumpTrueSleep();
      char sleepLog[48];
      formatTrueSleep(sleepLog, sizeof(sleepLog));
      LOG_INF("SET", "%s", sleepLog);
    } else if (index == kRefresh) {
      bumpRefresh();
      LOG_INF("SET", "%s", refreshLabel());
    } else if (index == kNight) {
      settings.nightMode = settings.nightMode ? 0 : 1;
      display.setInverted(settings.nightMode != 0);
      LOG_INF("SET", "Night mode %s", settings.nightMode ? "on" : "off");
    } else if (index == kFont) {
      auto screen = makeUniqueNoThrow<FontsScreen>(gfx, input);
      if (!screen) {
        LOG_ERR("SET", "OOM: fonts");
        return;
      }
      push(std::move(screen));
      return;
    } else if (index == kFontSize) {
      bumpFontEm();
      LOG_INF("SET", "Font size %upx", settings.fontEmPx);
    } else if (index == kMargin) {
      bumpMargin();
      LOG_INF("SET", "Margin %upx", settings.topMarginPx);
    } else if (hasTilt() && index == tiltIndex()) {
      settings.tiltPageTurn = settings.tiltPageTurn ? 0 : 1;
      LOG_INF("SET", "Tilt page turn %s", settings.tiltPageTurn ? "on" : "off");
    } else if (hasTilt() && index == gyroIndex()) {
      bumpGyroAutoOff();
      LOG_INF("SET", "Gyro auto-off %u sec", settings.gyroAutoOffSeconds);
    } else if (index == cacheIndex()) {
      if (!cacheArmed) {
        cacheArmed = true;
        cacheCleared = false;
      } else {
        BookCache::clearAll();
        cacheArmed = false;
        cacheCleared = true;
      }
    } else if (index == firmwareIndex()) {
      settings.save();
      goToFirmwareUpdate();
      return;
    } else {
      settings.save();
      finish();
      return;
    }
    settings.save();
    requestUpdate();
  }
}

void SettingsScreen::render() {
  gfx.clear(false);

  char clock[8];
  uint8_t hour = 0;
  uint8_t minute = 0;
  if (halClock.getLocalTime(hour, minute, settings.clockUtcOffsetQ)) {
    snprintf(clock, sizeof(clock), "%02u:%02u", hour, minute);
    gfx.drawCenteredText(FONT_UI_BOLD, 8, clock);
    shownMinute = minute;
  }

  char bat[16];
  snprintf(bat, sizeof(bat), "%u%%", static_cast<unsigned>(powerManager.getBatteryPercentage()));
  gfx.drawText(FONT_UI, gfx.width() - gfx.textWidth(FONT_UI, bat) - 12, 8, bat);

  char deep[48];
  char night[48];
  char fontSize[48];
  char margin[48];
  char tilt[48];
  char gyro[48];
  formatTrueSleep(deep, sizeof(deep));
  snprintf(night, sizeof(night), uiText::nightMode, settings.nightMode ? uiText::on : uiText::off);
  snprintf(fontSize, sizeof(fontSize), uiText::fontSizePx, settings.fontEmPx);
  if (settings.topMarginPx == 0) {
    snprintf(margin, sizeof(margin), "%s", uiText::topMarginNone);
  } else {
    snprintf(margin, sizeof(margin), uiText::topMarginPx, settings.topMarginPx);
  }
  snprintf(tilt, sizeof(tilt), uiText::tiltPageTurn, settings.tiltPageTurn ? uiText::on : uiText::off);
  formatGyroAutoOff(gyro, sizeof(gyro));

  const char* cacheLabel =
      cacheArmed ? uiText::clearCacheConfirm : (cacheCleared ? uiText::cacheCleared : uiText::clearCache);
  const char* labels[11];
  labels[0] = deep;
  labels[1] = refreshLabel();
  labels[2] = night;
  labels[3] = uiText::readingFont;
  labels[4] = fontSize;
  labels[5] = margin;
  if (hasTilt()) {
    labels[6] = tilt;
    labels[7] = gyro;
    labels[8] = cacheLabel;
    labels[9] = uiText::updateFirmware;
    labels[10] = uiText::back;
  } else {
    labels[6] = cacheLabel;
    labels[7] = uiText::updateFirmware;
    labels[8] = uiText::back;
  }

  const int rowH = gfx.lineHeight(FONT_UI) + 10;
  const int startY = 90;
  for (int i = 0; i < itemCount(); ++i) {
    ui::drawMenuRow(gfx, startY + i * rowH, rowH, labels[i], i == index);
  }

  gfx.drawCenteredText(FONT_UI, gfx.height() - 40, "yomu " YOMU_VERSION);
  presentUi();
}
