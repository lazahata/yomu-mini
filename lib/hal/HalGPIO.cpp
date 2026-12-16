#include "HalGPIO.h"

#include <HalTime.h>
#include <Logging.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "X4cPins.h"

HalGPIO gpio;

namespace x4c {

namespace {

DisplayController s_controller = DisplayController::Ssd1677;
uint8_t s_controllerVariant = 0;

constexpr uint8_t kUc81xxCmdVer = 0x70;

void pinOutput(const int8_t pin, const int level) {
  const auto g = static_cast<gpio_num_t>(pin);
  gpio_config_t cfg{};
  cfg.pin_bit_mask = 1ULL << pin;
  cfg.mode = GPIO_MODE_OUTPUT;
  gpio_config(&cfg);
  gpio_set_level(g, level);
}

void pinInput(const int8_t pin, const bool pullUp) {
  gpio_config_t cfg{};
  cfg.pin_bit_mask = 1ULL << pin;
  cfg.mode = GPIO_MODE_INPUT;
  cfg.pull_up_en = pullUp ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
  cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
  gpio_config(&cfg);
}

void epdWriteByte(uint8_t b) {
  for (uint8_t i = 0; i < 8; ++i) {
    gpio_set_level(static_cast<gpio_num_t>(kEpdMosi), (b & 0x80) ? 1 : 0);
    delayMicroseconds(1);
    gpio_set_level(static_cast<gpio_num_t>(kEpdSclk), 1);
    delayMicroseconds(1);
    gpio_set_level(static_cast<gpio_num_t>(kEpdSclk), 0);
    b <<= 1;
  }
}

bool readOemScreenType(uint8_t* out) {
  // Ensure NVS is mounted read-only if possible; do NOT erase factory hw_calib.
  const esp_err_t initErr = nvs_flash_init();
  if (initErr != ESP_OK && initErr != ESP_ERR_NVS_NO_FREE_PAGES && initErr != ESP_ERR_NVS_NEW_VERSION_FOUND) {
    return false;
  }
  nvs_handle_t h{};
  if (nvs_open("hw_calib", NVS_READONLY, &h) != ESP_OK) {
    return false;
  }
  uint8_t v = 0;
  const esp_err_t e = nvs_get_u8(h, "screenType", &v);
  nvs_close(h);
  if (e != ESP_OK) {
    return false;
  }
  *out = v;
  return true;
}

bool screenTypeIsUltraChip(const uint8_t st) { return st == 1 || st == 2 || st == 0x0B || st == 0x0C; }

bool verIdIsUc8179(const uint8_t id) { return id == 0x01 || id == 0x40; }

bool verIdIsUc8279(const uint8_t id) {
  return id == 0x02 || id == 0x03 || id == 0x41 || id == 0x42 || id == 0x67 || id == 0x68 || id == 0x69;
}

}  // namespace

DisplayController displayController() { return s_controller; }
uint8_t displayControllerVariant() { return s_controllerVariant; }

const char* displayControllerName() {
  switch (s_controller) {
    case DisplayController::Uc8179:
      return "UC8179";
    case DisplayController::Uc8279:
      return "UC8279";
    case DisplayController::Ssd1677:
    default:
      return "SSD1677";
  }
}

void detectDisplayController() {
  s_controller = DisplayController::Ssd1677;
  s_controllerVariant = 0;

  uint8_t screenType = 0;
  const bool haveScreenType = readOemScreenType(&screenType);
  if (haveScreenType) {
    LOG_DBG("XTDET", "NVS hw_calib/screenType=%u (%s)", screenType,
            screenTypeIsUltraChip(screenType) ? "UltraChip" : "default");
  }

  // Stock X4C half-duplex VER (0x70) probe on MOSI/SDA before SPI owns the pins.
  pinOutput(kEpdCs, 1);
  pinOutput(kEpdSclk, 0);
  pinOutput(kEpdDc, 1);
  pinOutput(kEpdMosi, 0);
  pinInput(kEpdBusy, false);

  gpio_hold_dis(static_cast<gpio_num_t>(kEpdRst));
  pinOutput(kEpdRst, 1);
  delay(10);
  gpio_set_level(static_cast<gpio_num_t>(kEpdRst), 0);
  delay(50);
  gpio_set_level(static_cast<gpio_num_t>(kEpdRst), 1);
  delay(50);

  const unsigned long busyStart = millis();
  while (millis() - busyStart < 300) {
    delay(1);
    if (gpio_get_level(static_cast<gpio_num_t>(kEpdBusy)) == 1) {
      break;
    }
  }

  gpio_set_level(static_cast<gpio_num_t>(kEpdCs), 0);
  gpio_set_level(static_cast<gpio_num_t>(kEpdDc), 0);
  epdWriteByte(kUc81xxCmdVer);
  gpio_set_level(static_cast<gpio_num_t>(kEpdDc), 1);
  delayMicroseconds(1);
  pinInput(kEpdMosi, false);
  delayMicroseconds(2);

  uint8_t ver[3] = {0, 0, 0};
  for (uint8_t i = 0; i < 3; ++i) {
    uint8_t b = 0;
    for (uint8_t bit = 0; bit < 8; ++bit) {
      gpio_set_level(static_cast<gpio_num_t>(kEpdSclk), 0);
      delayMicroseconds(1);
      gpio_set_level(static_cast<gpio_num_t>(kEpdSclk), 1);
      delayMicroseconds(1);
      b = static_cast<uint8_t>((b << 1) | (gpio_get_level(static_cast<gpio_num_t>(kEpdMosi)) ? 1u : 0u));
    }
    gpio_set_level(static_cast<gpio_num_t>(kEpdSclk), 0);
    delayMicroseconds(1);
    ver[i] = b;
  }
  gpio_set_level(static_cast<gpio_num_t>(kEpdCs), 1);

  // Release pins back to inputs before EpdBus takes over.
  pinInput(kEpdSclk, false);
  pinInput(kEpdMosi, false);
  pinInput(kEpdCs, true);
  pinInput(kEpdDc, false);
  pinInput(kEpdRst, false);

  const uint8_t id = ver[2];
  if (verIdIsUc8179(id)) {
    s_controller = DisplayController::Uc8179;
    s_controllerVariant = id;
    LOG_INF("XTDET", "X4C VER=%02X %02X %02X -> UC8179", ver[0], ver[1], ver[2]);
    return;
  }
  if (verIdIsUc8279(id)) {
    s_controller = DisplayController::Uc8279;
    s_controllerVariant = id;
    LOG_INF("XTDET", "X4C VER=%02X %02X %02X -> UC8279", ver[0], ver[1], ver[2]);
    return;
  }
  if (haveScreenType && !screenTypeIsUltraChip(screenType)) {
    LOG_INF("XTDET", "X4C VER=%02X %02X %02X -> SSD1677 (screenType=%u)", ver[0], ver[1], ver[2], screenType);
    return;
  }
  const bool nvs8179 = haveScreenType && (screenType == 1 || screenType == 0x0B);
  s_controller = nvs8179 ? DisplayController::Uc8179 : DisplayController::Uc8279;
  LOG_INF("XTDET", "X4C VER=%02X %02X %02X -> %s (%s)", ver[0], ver[1], ver[2], displayControllerName(),
          haveScreenType ? "NVS screenType" : "default");
}

}  // namespace x4c

namespace {

constexpr unsigned long kDebounceDelayMs = 5;

constexpr int8_t kButtonPins[7] = {
    x4c::kBtnBack,   // 0
    x4c::kBtnConfirm,  // 1
    x4c::kBtnLeft,   // 2
    x4c::kBtnRight,  // 3
    x4c::kBtnUp,     // 4
    x4c::kBtnDown,   // 5
    x4c::kBtnPower,  // 6
};

}  // namespace

void HalGPIO::begin() {
  // Latch master peripheral/panel rail (GPIO1) HIGH before probing the panel.
  const auto railPin = static_cast<gpio_num_t>(x4c::kPeripheralRailPin);
  gpio_hold_dis(railPin);
  gpio_config_t railCfg{};
  railCfg.pin_bit_mask = 1ULL << x4c::kPeripheralRailPin;
  railCfg.mode = GPIO_MODE_OUTPUT;
  gpio_config(&railCfg);
  gpio_set_level(railPin, 1);

  // Probe SSD1677 / UC8179 / UC8279 before SPI owns the display pins.
  x4c::detectDisplayController();

  // Configure all 7 discrete active-LOW buttons with internal pull-up.
  uint64_t btnMask = 0;
  for (const int8_t pin : kButtonPins) {
    btnMask |= (1ULL << pin);
  }
  gpio_config_t btnCfg{};
  btnCfg.pin_bit_mask = btnMask;
  btnCfg.mode = GPIO_MODE_INPUT;
  btnCfg.pull_up_en = GPIO_PULLUP_ENABLE;
  btnCfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
  gpio_config(&btnCfg);

  // Charge status input (GPIO21, active-HIGH while charging).
  gpio_config_t statCfg{};
  statCfg.pin_bit_mask = 1ULL << x4c::kChargeStatPin;
  statCfg.mode = GPIO_MODE_INPUT;
  statCfg.pull_up_en = GPIO_PULLUP_DISABLE;
  statCfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
  gpio_config(&statCfg);

  lastUsbConnected = isUsbConnected();
}

uint8_t HalGPIO::readRawState() const {
  uint8_t state = 0;
  for (uint8_t i = 0; i < 7; ++i) {
    if (gpio_get_level(static_cast<gpio_num_t>(kButtonPins[i])) == 0) {
      state |= static_cast<uint8_t>(1u << i);
    }
  }
  return state;
}

void HalGPIO::update() {
  const unsigned long now = millis();
  _pressedEvents = 0;
  _releasedEvents = 0;

  const uint8_t state = readRawState();
  if (state != _lastState) {
    _lastDebounceMs = now;
    _lastState = state;
  }

  if ((now - _lastDebounceMs) > kDebounceDelayMs && state != _currentState) {
    _pressedEvents = static_cast<uint8_t>(state & ~_currentState);
    _releasedEvents = static_cast<uint8_t>(_currentState & ~state);
    if (_pressedEvents) {
      _pressStartMs = now;
    }
    if (_releasedEvents) {
      _pressFinishMs = now;
    }
    if (_pressedEvents & (1u << BTN_POWER)) {
      _powerPressStartMs = now;
    }
    if (_releasedEvents & (1u << BTN_POWER)) {
      _powerPressFinishMs = now;
    }
    _currentState = state;
  }

  const bool connected = isUsbConnected();
  usbStateChanged = (connected != lastUsbConnected);
  lastUsbConnected = connected;
}

unsigned long HalGPIO::getHeldTime() const {
  if (_currentState != 0) {
    return millis() - _pressStartMs;
  }
  return _pressFinishMs - _pressStartMs;
}

unsigned long HalGPIO::getPowerButtonHeldTime() const {
  if (isPressed(BTN_POWER)) {
    return millis() - _powerPressStartMs;
  }
  return _powerPressFinishMs - _powerPressStartMs;
}

bool HalGPIO::verifyPowerButtonWakeup(const uint16_t requiredDurationMs, const bool shortPressAllowed) {
  if (shortPressAllowed) {
    return true;
  }
  const unsigned long calibration = millis();
  const unsigned long calibratedDuration = (calibration < requiredDurationMs) ? (requiredDurationMs - calibration) : 1;

  const unsigned long start = millis();
  update();
  while (!isPressed(BTN_POWER) && millis() - start < 1000) {
    delay(10);
    update();
  }
  if (!isPressed(BTN_POWER)) {
    return false;
  }
  do {
    delay(10);
    update();
  } while (isPressed(BTN_POWER) && getPowerButtonHeldTime() < calibratedDuration);
  return getPowerButtonHeldTime() >= calibratedDuration;
}

bool HalGPIO::isUsbConnected() const {
  return gpio_get_level(static_cast<gpio_num_t>(x4c::kChargeStatPin)) == 1;
}

HalGPIO::WakeupReason HalGPIO::getWakeupReason() const {
  const auto wakeupCause = esp_sleep_get_wakeup_cause();
  const auto resetReason = esp_reset_reason();
  const bool usbConnected = isUsbConnected();

  if (resetReason == ESP_RST_DEEPSLEEP &&
      (wakeupCause == ESP_SLEEP_WAKEUP_GPIO || wakeupCause == ESP_SLEEP_WAKEUP_EXT1)) {
    return WakeupReason::PowerButton;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_POWERON && !usbConnected) {
    return WakeupReason::PowerButton;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_UNKNOWN && usbConnected) {
    return WakeupReason::AfterFlash;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_POWERON && usbConnected) {
    return WakeupReason::AfterUSBPower;
  }
  return WakeupReason::Other;
}
