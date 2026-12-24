#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>

#include <cstdint>
#include <string>
#include <vector>

// Thin wrapper over ESP-IDF esp_wifi for STA-only join. No AP/hotspot mode.
class WifiManager {
 public:
  struct Network {
    std::string ssid;
    int32_t rssi;
    bool encrypted;
  };

  enum class ConnectState { Connecting, Connected, Failed };

  static constexpr unsigned long kConnectTimeoutMs = 15000;
  static constexpr unsigned long kAutoConnectTimeoutMs = 8000;

  void startScan();
  bool scanComplete(std::vector<Network>& out);

  void connect(const char* ssid, const char* password, unsigned long timeoutMs = kConnectTimeoutMs);
  void abortConnect();
  ConnectState pollConnect();
  void prepareForTransfer();
  void pollReconnect();
  void disconnect();
  void shutdown();

  bool isConnected() const;
  std::string localIP() const;
  std::string ssid() const;

 private:
  bool ensureStarted();
  static void onEvent(void* arg, const char* base, int32_t id, void* data);

  mutable portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  unsigned long connectStartMs = 0;
  unsigned long connectTimeoutMs = kConnectTimeoutMs;
  bool started = false;
  bool initialized = false;
  bool scanRunning = false;
  bool scanDone = false;
  bool scanFailed = false;
  uint32_t scanStatus = 0;
  bool connecting = false;
  bool connected = false;
  bool connectFailed = false;
  bool autoReconnect = false;
  bool reconnectPending = false;
  bool intentionalDisconnect = false;
  uint32_t lastReconnectMs = 0;
  uint8_t connectRetries = 0;
  uint8_t lastDisconnectReason = 0;
  uint32_t connectEpoch = 0;
  uint32_t ipAddr = 0;
  std::string currentSsid;
};

extern WifiManager wifiManager;
