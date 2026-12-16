#pragma once

#include <cstdint>

namespace x4c {

// Xteink X4 Classic (ESP32-S3, 16 MB DIO flash, 8 MB octal PSRAM, 800x480 landscape panel).
constexpr uint16_t kDisplayWidth = 800;
constexpr uint16_t kDisplayHeight = 480;
constexpr uint16_t kDisplayWidthBytes = kDisplayWidth / 8;
constexpr uint32_t kDisplayBufferSize = static_cast<uint32_t>(kDisplayWidthBytes) * kDisplayHeight;

// Dedicated display SPI (no MISO; half-duplex probe clocks on MOSI/SDA).
constexpr int8_t kEpdSclk = 12;
constexpr int8_t kEpdMosi = 11;
constexpr int8_t kEpdCs = 13;
constexpr int8_t kEpdDc = 14;
constexpr int8_t kEpdRst = 10;
constexpr int8_t kEpdBusy = 18;
constexpr uint32_t kEpdSpiHz = 10000000;

// Master peripheral/panel rail (GPIO1).
constexpr int8_t kPeripheralRailPin = 1;

// Native 1-bit SDMMC (slot 1) + active-LOW power/data-path gate.
constexpr int8_t kSdmmcClk = 41;
constexpr int8_t kSdmmcCmd = 42;
constexpr int8_t kSdmmcD0 = 40;
constexpr uint8_t kSdmmcWidth = 1;
constexpr int8_t kSdPowerPin = 6;

// Seven discrete active-LOW GPIO buttons (four bottom + two side + power).
constexpr int8_t kBtnBack = 9;
constexpr int8_t kBtnConfirm = 8;
constexpr int8_t kBtnLeft = 5;
constexpr int8_t kBtnRight = 2;
constexpr int8_t kBtnUp = 0;     // side-left
constexpr int8_t kBtnDown = 7;   // side-right
constexpr int8_t kBtnPower = 3;

// Charge status pin (active-HIGH while charging).
constexpr int8_t kChargeStatPin = 21;

// Shared I2C bus (CW2017 fuel gauge, BM8563/PCF8563 RTC, QMI8658 IMU).
constexpr int8_t kI2cSda = 39;
constexpr int8_t kI2cScl = 38;
constexpr uint32_t kI2cHz = 400000;
constexpr uint8_t kAddrCw2017 = 0x63;
constexpr uint8_t kAddrPcf8563 = 0x51;
constexpr uint8_t kAddrQmi8658 = 0x6B;
constexpr uint8_t kAddrQmi8658Alt = 0x6A;

enum class DisplayController : uint8_t { Ssd1677, Uc8179, Uc8279 };

// Runtime panel controller state populated at boot by detectDisplayController().
DisplayController displayController();
uint8_t displayControllerVariant();
const char* displayControllerName();
void detectDisplayController();

}  // namespace x4c
