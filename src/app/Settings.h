#pragma once

#include <cstdint>

struct Settings {
  static constexpr uint32_t MAGIC = 0x48585443;  // "HXTC"
  static constexpr uint16_t VERSION = 11;
  static constexpr uint16_t kMinVersion = 3;
  static constexpr const char* kDir = "/.yomu";
  static constexpr const char* kPath = "/.yomu/settings.bin";
  static constexpr const char* kTmpPath = "/.yomu/settings.bin.tmp";
  static constexpr const char* kBakPath = "/.yomu/settings.bin.bak";
  // trueSleepMinutes: 0 = none, else 5 / 10 / 15 minutes.
  static constexpr uint8_t kSleepNone = 0;
  static constexpr uint8_t kSleep5Min = 5;
  static constexpr uint8_t kSleep10Min = 10;
  static constexpr uint8_t kSleep15Min = 15;
  uint32_t magic = MAGIC;
  uint16_t version = VERSION;
  uint8_t gyroAutoOffSeconds = 60;  // IMU auto-lock; 0 = none, else 30/45/60. Same slot as old clockModeSeconds.
  uint8_t refreshEveryNPages = 5;
  uint8_t nightMode = 0;
  uint8_t tiltPageTurn = 0;  // 0 = off, 1 = on (flick either direction pages forward)
  char lastBookPath[200]{};
  uint8_t trueSleepMinutes = kSleepNone;  // deep sleep; see kSleep*
  static constexpr uint8_t kClockTzUnset = 0;
  static constexpr uint8_t kClockTzAuto = 1;
  static constexpr uint8_t kClockTzManual = 2;
  static constexpr uint8_t kUtcOffsetMax = 104;
  uint8_t clockHasBeenSynced = 0;         // timezone mode: kClockTzUnset / kClockTzAuto / kClockTzManual
  uint8_t clockUtcOffsetQ = 48;           // 48 = UTC+0; 15-minute steps, 0 = UTC-12, 104 = UTC+14
  uint16_t ntpSyncYear = 0;               // reserved (was firmware NTP year; kept for settings.bin layout)
  uint8_t ntpSyncMonth = 0;               // reserved (was firmware NTP month; kept for settings.bin layout)
  char fontFile[80]{};                    // empty, or a .ttf / .otf / .ttc basename in /.yomu/fonts/
  // Was the UI language. Kept so settings.bin stays the same size.
  uint8_t reservedLanguage = 0;
  uint8_t fontFaceIndex = 0;              // face index within a .ttc collection (0 for single-face files)
  static constexpr uint8_t kFontEmMin = 48;
  static constexpr uint8_t kFontEmMax = 60;
  static constexpr uint8_t kFontEmStep = 2;
  static constexpr uint8_t kFontEmDefault = 48;
  uint8_t fontEmPx = kFontEmDefault;      // reading em size in px: 48..60 in 2px steps
  static constexpr uint8_t kMarginMin = 4;
  static constexpr uint8_t kMarginMax = 16;
  static constexpr uint8_t kMarginStep = 2;
  static constexpr uint8_t kMarginDefault = 4;
  uint8_t topMarginPx = kMarginDefault;   // top/bottom text margin in px: 4..16 in 2px steps (full-page pictures stay full bleed)

  void load();
  void save() const;
  unsigned long gyroAutoOffTimeoutMs() const;
  unsigned long trueSleepTimeoutMs() const;
};

extern Settings settings;
