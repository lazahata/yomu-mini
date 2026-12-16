#include <Gfx.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <HalTime.h>
#include <Logging.h>
#include <ScratchHeap.h>
#include <TypesetBook.h>
#include <X4cPins.h>
#include <builtinFonts/all.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_task_wdt.h>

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

static void appSetup() {
  (void)esp_task_wdt_add(nullptr);

  HalSystem::begin();
  gpio.begin();
  // Scratch hole first, framebuffer second: see ScratchHeap::reserve.
  // WifiSession::end() restarts so this runs again on a clean heap.
  ScratchHeap::reserve(x4c::kDisplayWidth, x4c::kDisplayHeight);
  powerManager.begin();
  halTiltSensor.begin();
  halClock.begin();

  const auto wakeupReason = gpio.getWakeupReason();
  LOG_INF("MAIN", "yomu " YOMU_VERSION " board=x4c panel=%s wake=%s rst=%d bat=%u%% panic=%d",
          x4c::displayControllerName(), wakeupName(wakeupReason), static_cast<int>(esp_reset_reason()),
          static_cast<unsigned>(powerManager.getBatteryPercentage()), HalSystem::isRebootFromPanic() ? 1 : 0);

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
  // Cancel pending OTA rollback once storage and display are confirmed healthy.
  esp_ota_mark_app_valid_cancel_rollback();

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

static void appLoop() {
  feedLoopWDT();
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

extern "C" void app_main(void) {
  appSetup();
  for (;;) {
    appLoop();
  }
}
