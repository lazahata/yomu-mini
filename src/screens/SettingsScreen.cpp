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
enum class Item : uint8_t {
  Sleep,
  Refresh,
  Night,
  Font,
  FontSize,
  Margin,
  Tilt,
  GyroAutoOff,
  ClearCache,
  UpdateFirmware,
  Back,
};

struct ItemList {
  const Item* items;
  int count;
};

constexpr Item kItemsWithTilt[] = {
    Item::Sleep,      Item::Refresh,        Item::Night,      Item::Font,
    Item::FontSize,   Item::Margin,         Item::Tilt,       Item::GyroAutoOff,
    Item::ClearCache, Item::UpdateFirmware, Item::Back,
};

constexpr Item kItemsNoTilt[] = {
    Item::Sleep,      Item::Refresh,        Item::Night, Item::Font,
    Item::FontSize,   Item::Margin,         Item::ClearCache,
    Item::UpdateFirmware, Item::Back,
};

// Tilt page-turn is offered when the QMI8658 IMU answers.
ItemList activeItems() {
  if (halTiltSensor.isAvailable()) {
    return {kItemsWithTilt, static_cast<int>(sizeof(kItemsWithTilt) / sizeof(kItemsWithTilt[0]))};
  }
  return {kItemsNoTilt, static_cast<int>(sizeof(kItemsNoTilt) / sizeof(kItemsNoTilt[0]))};
}

void bumpFontEm() {
  if (settings.fontEmPx < Settings::kFontEmMin || settings.fontEmPx >= Settings::kFontEmMax ||
      ((settings.fontEmPx - Settings::kFontEmMin) % Settings::kFontEmStep) != 0) {
    settings.fontEmPx = Settings::kFontEmMin;
  } else {
    settings.fontEmPx = static_cast<uint8_t>(settings.fontEmPx + Settings::kFontEmStep);
  }
}

void bumpMargin() {
  if (settings.topMarginPx < Settings::kMarginMin || settings.topMarginPx >= Settings::kMarginMax ||
      ((settings.topMarginPx - Settings::kMarginMin) % Settings::kMarginStep) != 0) {
    settings.topMarginPx = Settings::kMarginMin;
  } else {
    settings.topMarginPx = static_cast<uint8_t>(settings.topMarginPx + Settings::kMarginStep);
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

const char* formatItemLabel(const Item item, char* buf, const size_t bufSize, const bool cacheArmed,
                            const bool cacheCleared) {
  switch (item) {
    case Item::Sleep:
      if (settings.trueSleepMinutes == Settings::kSleepNone) {
        return uiText::powerOffNone;
      }
      snprintf(buf, bufSize, uiText::powerOffMin, settings.trueSleepMinutes);
      return buf;
    case Item::Refresh:
      if (settings.refreshEveryNPages == 1) {
        return uiText::refreshEveryPage;
      }
      snprintf(buf, bufSize, uiText::refreshEveryN, settings.refreshEveryNPages);
      return buf;
    case Item::Night:
      snprintf(buf, bufSize, uiText::nightMode, settings.nightMode ? uiText::on : uiText::off);
      return buf;
    case Item::Font:
      return uiText::readingFont;
    case Item::FontSize:
      snprintf(buf, bufSize, uiText::fontSizePx, settings.fontEmPx);
      return buf;
    case Item::Margin:
      snprintf(buf, bufSize, uiText::topMarginPx, settings.topMarginPx);
      return buf;
    case Item::Tilt:
      snprintf(buf, bufSize, uiText::tiltPageTurn, settings.tiltPageTurn ? uiText::on : uiText::off);
      return buf;
    case Item::GyroAutoOff:
      if (settings.gyroAutoOffSeconds == 0) {
        return uiText::gyroAutoOffNone;
      }
      snprintf(buf, bufSize, uiText::gyroAutoOffSec, settings.gyroAutoOffSeconds);
      return buf;
    case Item::ClearCache:
      if (cacheArmed) {
        return uiText::clearCacheConfirm;
      }
      return cacheCleared ? uiText::cacheCleared : uiText::clearCache;
    case Item::UpdateFirmware:
      return uiText::updateFirmware;
    case Item::Back:
      return uiText::back;
  }
  return "";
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
  const ItemList list = activeItems();
  if (index >= list.count) {
    index = list.count - 1;
  }
  if (ui::applyDelta(index, input.consumeNavigationDelta(), list.count)) {
    cacheArmed = false;
    requestUpdate();
  } else if (input.wasReleased(MappedInput::Button::Confirm)) {
    switch (list.items[index]) {
      case Item::Sleep:
        bumpTrueSleep();
        LOG_INF("SET", "Auto power-off %u min", settings.trueSleepMinutes);
        break;
      case Item::Refresh:
        bumpRefresh();
        LOG_INF("SET", "Full refresh every %u pages", settings.refreshEveryNPages);
        break;
      case Item::Night:
        settings.nightMode = settings.nightMode ? 0 : 1;
        display.setInverted(settings.nightMode != 0);
        LOG_INF("SET", "Night mode %s", settings.nightMode ? "on" : "off");
        break;
      case Item::Font: {
        auto screen = makeUniqueNoThrow<FontsScreen>(gfx, input);
        if (!screen) {
          LOG_ERR("SET", "OOM: fonts");
          return;
        }
        push(std::move(screen));
        return;
      }
      case Item::FontSize:
        bumpFontEm();
        LOG_INF("SET", "Font size %upx", settings.fontEmPx);
        break;
      case Item::Margin:
        bumpMargin();
        LOG_INF("SET", "Margin %upx", settings.topMarginPx);
        break;
      case Item::Tilt:
        settings.tiltPageTurn = settings.tiltPageTurn ? 0 : 1;
        LOG_INF("SET", "Tilt page turn %s", settings.tiltPageTurn ? "on" : "off");
        break;
      case Item::GyroAutoOff:
        bumpGyroAutoOff();
        LOG_INF("SET", "Gyro auto-off %u sec", settings.gyroAutoOffSeconds);
        break;
      case Item::ClearCache:
        if (!cacheArmed) {
          cacheArmed = true;
          cacheCleared = false;
        } else {
          BookCache::clearAll();
          cacheArmed = false;
          cacheCleared = true;
        }
        break;
      case Item::UpdateFirmware:
        settings.save();
        goToFirmwareUpdate();
        return;
      case Item::Back:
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

  const ItemList list = activeItems();
  const int rowH = gfx.lineHeight(FONT_UI) + 10;
  const int startY = 90;
  char labelBuf[48];
  for (int i = 0; i < list.count; ++i) {
    const char* label = formatItemLabel(list.items[i], labelBuf, sizeof(labelBuf), cacheArmed, cacheCleared);
    ui::drawMenuRow(gfx, startY + i * rowH, rowH, label, i == index);
  }

  gfx.drawCenteredText(FONT_UI, gfx.height() - 40, "yomu " YOMU_VERSION);
  presentUi();
}
