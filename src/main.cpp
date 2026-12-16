#include <Arduino.h>
#include <BoardConfig.h>
#include <Gfx.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <Logging.h>
#include <ScratchHeap.h>
#include <TypesetBook.h>
#include <WiFi.h>
#include <builtinFonts/all.h>

#include "app/MappedInput.h"
#include "app/Power.h"
#include "app/ReadingFont.h"
#include "app/SdLog.h"
#include "app/Settings.h"
#include "network/WifiCredentialStore.h"
#include "ui/ScreenManager.h"
#include "ui/UiText.h"
#include "ui/fontIds.h"

#ifndef YOMU_VERSION
#define YOMU_VERSION "dev"
#endif

// FreeType face open and the scan converter share this task with EPUB inflate.
// 8 KB overflows inside FT_Open_Face. 24 KB covers that plus the SD write path.
SET_LOOP_TASK_STACK_SIZE(24 * 1024);

Gfx gfx(display);
MappedInput mappedInput(gpio);
ScreenManager screenManager(gfx, mappedInput);

EpdFont ui12RegularFont(&ubuntu_12_medium);
EpdFont ui12BoldFont(&ubuntu_12_bold);
EpdFont uiJpFont(&jp_12);
EpdFontFamily ui12Family(&ui12RegularFont, &ui12BoldFont);
EpdFontFamily ui12BoldFamily(&ui12BoldFont, &ui12BoldFont);
EpdFontFamily uiJpFamily(&uiJpFont);

static const char* wakeupName(HalGPIO::WakeupReason reason) {
  switch (reason) {
    case HalGPIO::WakeupReason::PowerButton:
      return "power";
    case HalGPIO::WakeupReason::AfterFlash:
      return "flash";
    case HalGPIO::WakeupReason::AfterUSBPower:
      return "usb";
    default:
      return "other";
  }
}

// A card from an older directory name still opens.
static void migrateDataDir() {
  if (Storage.exists(Settings::kDir)) {
    return;
  }
  const char* previous[] = {"/.crossjp", "/.crossxtch"};
  for (const char* old : previous) {
    if (!Storage.exists(old)) {
      continue;
    }
    if (Storage.rename(old, Settings::kDir)) {
      LOG_INF("MAIN", "Renamed %s -> %s", old, Settings::kDir);
    } else {
      LOG_ERR("MAIN", "Could not rename %s -> %s", old, Settings::kDir);
    }
    return;
  }
}

static void setupDisplayAndFonts() {
  display.begin();
  MappedInput::installBusyWaitPoll();
  gfx.begin();
  gfx.insertFont(FONT_UI, &ui12Family);
  gfx.insertFont(FONT_UI_BOLD, &ui12BoldFamily);
  gfx.setFallbackFont(&uiJpFamily);
}

void setup() {
#ifdef ENABLE_SERIAL_LOG
  logSerial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);
#endif
#endif

  WiFi.mode(WIFI_OFF);

  HalSystem::begin();
  gpio.begin();
  // Scratch hole first, framebuffer second: see ScratchHeap::reserve.
  // WifiSession::end() restarts so this runs again on a clean heap.
  ScratchHeap::reserve(BoardConfig::ACTIVE.displayWidth, BoardConfig::ACTIVE.displayHeight);
  powerManager.begin();
  halTiltSensor.begin();
  halClock.begin();

  const auto wakeupReason = gpio.getWakeupReason();
  LOG_INF("MAIN", "yomu " YOMU_VERSION " board=%s wake=%s bat=%u%% panic=%d", BoardConfig::ACTIVE.name,
          wakeupName(wakeupReason), static_cast<unsigned>(powerManager.getBatteryPercentage()),
          HalSystem::isRebootFromPanic() ? 1 : 0);

  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD init failed");
    setupDisplayAndFonts();
    screenManager.showMessage(uiText::sdCardError);
    return;
  }
  LOG_INF("MAIN", "SD ready");
  migrateDataDir();
  sdlog::begin();

  HalSystem::checkPanic();
  settings.load();
  ReadingFont::migrate();
  wifiCredentials.load();
  Frontlight.begin(0, 0, false);

  bool recoveryFirmware = false;
  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
      if (!gpio.verifyPowerButtonWakeup(800, true)) {
        LOG_INF("MAIN", "Power press too short, sleeping");
        sdlog::flush();
        powerManager.startDeepSleep(gpio);
      } else {
        LOG_INF("MAIN", "Power wake, waiting for button release");
        power::noteWakeHold();
        const unsigned long settleStart = millis();
        while (millis() - settleStart < 500) {
          gpio.update();
          delay(10);
        }
        // Side-left is GPIO0, an ESP32-S3 strap. Recovery is the side-right key.
        if (gpio.isPressed(HalGPIO::BTN_DOWN)) {
          recoveryFirmware = true;
          LOG_INF("MAIN", "Recovery firmware mode (DOWN + POWER)");
        }
      }
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      LOG_INF("MAIN", "USB-power wake, sleeping");
      sdlog::flush();
      powerManager.startDeepSleep(gpio);
      break;
    default:
      break;
  }

  setupDisplayAndFonts();
  display.setInverted(settings.nightMode != 0);
  LOG_INF("MAIN", "Display up night=%u", settings.nightMode);

  if (recoveryFirmware) {
    screenManager.goToFirmwareUpdate(true);
    return;
  }

  if (wakeupReason == HalGPIO::WakeupReason::PowerButton && settings.lastBookPath[0] != '\0' &&
      Storage.exists(settings.lastBookPath) && TypesetBook::hasBookExt(settings.lastBookPath)) {
    LOG_INF("MAIN", "Resume %s", settings.lastBookPath);
    screenManager.goToReader(settings.lastBookPath);
  } else {
    LOG_INF("MAIN", "Go home (last='%s')", settings.lastBookPath);
    screenManager.goHome();
  }
}

void loop() {
  mappedInput.update();
  if (power::consumeWakeRelease(gpio)) {
    return;
  }
  power::noteUserActivity(gpio);
  if (power::maybeSleep(gpio, settings)) {
    return;
  }
  if (power::maybeToggleTiltLock(gpio)) {
    return;
  }
  const uint8_t tiltMode = power::tiltLocked() ? TiltPageTurn::TILT_OFF : settings.tiltPageTurn;
  halTiltSensor.update(tiltMode, PanelOrientation::PORTRAIT, screenManager.isReader());
  screenManager.loop();
  sdlog::poll();
  power::idleDelay();
}
