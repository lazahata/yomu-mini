#include "screens/MessageScreen.h"

#include <Gfx.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalTiltSensor.h>
#include <Logging.h>
#include <esp_system.h>

#include <cstdio>

#include "ui/UiText.h"
#include "ui/fontIds.h"

MessageScreen::MessageScreen(Gfx& gfx, MappedInput& input, const char* message, const bool allowHome)
    : Screen("Message", gfx, input), allowHome(allowHome) {
  snprintf(text, sizeof(text), "%s", message ? message : "");
}

void MessageScreen::loop() {
  if (allowHome && Storage.ready()) {
    if (input.wasReleased(MappedInput::Button::Confirm) || input.wasReleased(MappedInput::Button::Back)) {
      goHome();
    }
    return;
  }

  if (input.wasReleased(MappedInput::Button::Confirm)) {
    if (Storage.begin()) {
      LOG_INF("MSG", "SD ready, restarting");
      esp_restart();
    }
    LOG_ERR("MSG", "SD retry failed");
    requestUpdate();
  } else if (input.wasReleased(MappedInput::Button::Back)) {
    LOG_INF("MSG", "Sleeping after SD error");
    HalPowerManager::Lock powerLock;
    display.setInverted(false);
    display.clearScreen(0xFF);
    display.displayBuffer(HalDisplay::FULL_REFRESH);
    halTiltSensor.deepSleep();
    display.deepSleep();
    powerManager.startDeepSleep(gpio);
  }
}

void MessageScreen::render() {
  gfx.clear(false);
  if (allowHome && Storage.ready()) {
    gfx.drawCenteredText(FONT_UI_BOLD, gfx.height() / 2, text);
  } else {
    gfx.drawCenteredText(FONT_UI_BOLD, gfx.height() / 2 - 20, text);
    gfx.drawCenteredText(FONT_UI, gfx.height() / 2 + 20, uiText::confirmRetry);
  }
  presentUi();
}
