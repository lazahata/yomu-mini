#pragma once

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

  enum class ConnectState { Idle, Connecting, Connected, Failed };

  static constexpr unsigned long kConnectTimeoutMs = 15000;
  static constexpr unsigned long kAutoConnectTimeoutMs = 8000;

  void startScan();
  bool scanComplete(std::vector<Network>& out);

  void connect(const char* ssid, const char* password, unsigned long timeoutMs = kConnectTimeoutMs);
  void abortConnect();
  ConnectState pollConnect();
  void prepareForTransfer();
  void disconnect();

  bool isActive() const { return started; }
  bool isConnected() const { return connected; }
  std::string localIP() const;
  std::string ssid() const;

 private:
  bool ensureStarted();
  static void onEvent(void* arg, const char* base, int32_t id, void* data);

  unsigned long connectStartMs = 0;
  unsigned long connectTimeoutMs = kConnectTimeoutMs;
  bool started = false;
  bool initialized = false;
  volatile bool scanRunning = false;
  volatile bool scanDone = false;
  volatile bool scanFailed = false;
  volatile uint32_t scanStatus = 0;
  volatile bool connecting = false;
  volatile bool connected = false;
  volatile bool connectFailed = false;
  volatile bool autoReconnect = false;
  volatile uint8_t connectRetries = 0;
  volatile uint8_t lastDisconnectReason = 0;
  volatile uint32_t ipAddr = 0;
  std::string currentSsid;
};

extern WifiManager wifiManager;
