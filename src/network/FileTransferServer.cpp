#include "network/FileTransferServer.h"

#include <HalClock.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <HalTime.h>
#include <Logging.h>
#include <Memory.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <mdns.h>

#include <cstdio>
#include <cstring>

#include "app/BookCache.h"
#include "app/ReadingFont.h"
#include "app/SdLog.h"
#include "app/Settings.h"
#include "network/FileTransferDetail.h"
#include "network/HttpServer.h"
#include "network/WifiManager.h"
#include "network/html/FileManagerPage.generated.h"

#ifndef YOMU_VERSION
#define YOMU_VERSION "dev"
#endif

FileTransferServer::FileTransferServer() = default;
FileTransferServer::~FileTransferServer() { stop(); }

bool FileTransferServer::begin() {
  server = makeUniqueNoThrow<HttpServer>(80);
  if (!server) {
    LOG_ERR("XFER", "OOM: HttpServer");
    return false;
  }

  static const char* kCollectedHeaders[] = {"X-File-Path", "X-File-Name", "X-Upload-Offset", "X-Upload-Total",
                                            "X-Chunk-Crc", "X-Upload-Crc"};
  server->collectHeaders(kCollectedHeaders, 6);

  if (!installUploadHandler()) {
    return false;
  }

  server->on("/", HttpMethod::Get, [this]() { handleRoot(); });
  server->on("/api/status", HttpMethod::Get, [this]() { handleStatus(); });
  server->on("/api/time", HttpMethod::Post, [this]() { handleTime(); });
  server->on("/api/timezone", HttpMethod::Post, [this]() { handleTimezone(); });
  server->on("/api/files", HttpMethod::Get, [this]() { handleFileList(); });
  server->on("/api/fonts", HttpMethod::Get, [this]() { handleFonts(); });
  server->on("/api/fonts/select", HttpMethod::Post, [this]() { handleFontSelect(); });
  server->on("/api/fonts/delete", HttpMethod::Post, [this]() { handleFontDelete(); });
  server->on("/download", HttpMethod::Get, [this]() { handleDownload(); });
  server->on("/upload/status", HttpMethod::Get, [this]() { handleUploadStatus(); });
  server->on("/upload/cancel", HttpMethod::Post, [this]() { handleUploadCancel(); });
  server->on("/mkdir", HttpMethod::Post, [this]() { handleMkdir(); });
  server->on("/rename", HttpMethod::Post, [this]() { handleRename(); });
  server->on("/move", HttpMethod::Post, [this]() { handleMove(); });
  server->on("/delete", HttpMethod::Post, [this]() { handleDelete(); });
  server->onNotFound([this]() { handleNotFound(); });

  if (!server->begin()) {
    server.reset();
    return false;
  }
  running = true;

  upload.writeBuffer = makeUniqueNoThrow<uint8_t[]>(UploadState::kWriteBufferSize);
  upload.writeBufferPos = 0;

  mdnsHostname = "x4c";
  mdnsStarted = (mdns_init() == ESP_OK && mdns_hostname_set(mdnsHostname.c_str()) == ESP_OK &&
                 mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0) == ESP_OK);
  const unsigned freeHeap = static_cast<unsigned>(esp_get_free_heap_size());
  const unsigned maxAlloc = static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (mdnsStarted) {
    LOG_INF("XFER", "Server started on port 80, mdns=%s.local freeHeap=%u maxAlloc=%u", mdnsHostname.c_str(), freeHeap,
            maxAlloc);
  } else {
    mdns_free();
    LOG_ERR("XFER", "mDNS failed to start");
    mdnsHostname.clear();
    LOG_INF("XFER", "Server started on port 80, freeHeap=%u maxAlloc=%u", freeHeap, maxAlloc);
  }
  return true;
}

void FileTransferServer::stop() {
  resetUpload(true);
  sdlog::setDeferred(false);
  sdlog::flush();
  if (mdnsStarted) {
    mdns_free();
    mdnsStarted = false;
    mdnsHostname.clear();
  }
  if (server) {
    server->stop();
    server.reset();
  }
  running = false;
  LOG_INF("XFER", "Server stopped");
}

void FileTransferServer::handleClient() {
  if (server && wifiManager.isConnected()) {
    server->handleClient();
  }
}

void FileTransferServer::handleRoot() const {
  server->sendHeader("Content-Encoding", "gzip");
  server->sendHeader("Cache-Control", "no-store");
  server->sendBytes(200, "text/html; charset=utf-8", kFileManagerPageGz, kFileManagerPageGzLen);
}

void FileTransferServer::handleStatus() const {
  const std::string ip = wifiManager.localIP();
  const std::string ssid = wifiManager.ssid();
  char json[320];
  snprintf(json, sizeof(json),
           "{\"version\":\"" YOMU_VERSION
           "\",\"ip\":\"%s\",\"ssid\":\"%s\",\"freeHeap\":%lu,\"uptime\":%lu,\"utcOffsetQ\":%u,"
           "\"tzManual\":%s,\"rtc\":%s}",
           ip.c_str(), ssid.c_str(), static_cast<unsigned long>(esp_get_free_heap_size()),
           static_cast<unsigned long>(millis() / 1000), settings.clockUtcOffsetQ,
           settings.clockHasBeenSynced == Settings::kClockTzManual ? "true" : "false",
           halClock.isAvailable() ? "true" : "false");
  server->send(200, "application/json", json);
}

void FileTransferServer::handleTime() {
  const bool hasTime = server->hasArg("h") || server->hasArg("m") || server->hasArg("s");
  const bool hasOffset = server->hasArg("offsetQ");
  if (!hasTime && !hasOffset) {
    server->send(400, "application/json", "{\"ok\":false,\"error\":\"Missing time or offsetQ\"}");
    return;
  }

  int year = 2026;
  int month = 1;
  int day = 1;
  int hour = 0;
  int minute = 0;
  int second = 0;
  if (hasTime) {
    if (!server->hasArg("h") || !server->hasArg("m") || !server->hasArg("s")) {
      server->send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid UTC time\"}");
      return;
    }
    hour = atoi(server->arg("h").c_str());
    minute = atoi(server->arg("m").c_str());
    second = atoi(server->arg("s").c_str());
    if (server->hasArg("y")) year = atoi(server->arg("y").c_str());
    if (server->hasArg("mo")) month = atoi(server->arg("mo").c_str());
    if (server->hasArg("d")) day = atoi(server->arg("d").c_str());
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59 || month < 1 || month > 12 ||
        day < 1 || day > 31) {
      server->send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid UTC time\"}");
      return;
    }
  }

  uint8_t newOffsetQ = settings.clockUtcOffsetQ;
  uint8_t newTzMode = settings.clockHasBeenSynced;
  if (hasOffset) {
    const int q = atoi(server->arg("offsetQ").c_str());
    if (q < 0 || q > Settings::kUtcOffsetMax) {
      server->send(400, "application/json", "{\"ok\":false,\"error\":\"offsetQ must be 0-104\"}");
      return;
    }
    newOffsetQ = static_cast<uint8_t>(q);
    const bool manual = server->hasArg("manual") && server->arg("manual") == "1";
    newTzMode = manual ? Settings::kClockTzManual : Settings::kClockTzAuto;
  }

  bool rtcSet = false;
  if (hasTime) {
    if (halClock.isAvailable()) {
      if (!halClock.setUtc(static_cast<uint16_t>(year), static_cast<uint8_t>(month), static_cast<uint8_t>(day),
                           static_cast<uint8_t>(hour), static_cast<uint8_t>(minute), static_cast<uint8_t>(second))) {
        server->send(500, "application/json", "{\"ok\":false,\"error\":\"Could not set RTC\"}");
        return;
      }
      rtcSet = true;
    } else if (!hasOffset) {
      server->send(503, "application/json", "{\"ok\":false,\"error\":\"RTC not available\"}");
      return;
    }
  }

  if (hasOffset && (settings.clockUtcOffsetQ != newOffsetQ || settings.clockHasBeenSynced != newTzMode)) {
    settings.clockUtcOffsetQ = newOffsetQ;
    settings.clockHasBeenSynced = newTzMode;
    settings.save();
    LOG_INF("XFER", "Timezone set to q=%u (%s)", static_cast<unsigned>(newOffsetQ),
            newTzMode == Settings::kClockTzManual ? "manual" : "auto");
  }

  char json[96];
  snprintf(json, sizeof(json), "{\"ok\":true,\"rtc\":%s,\"utcOffsetQ\":%u}",
           (hasTime ? rtcSet : halClock.isAvailable()) ? "true" : "false",
           static_cast<unsigned>(settings.clockUtcOffsetQ));
  server->send(200, "application/json", json);
}

void FileTransferServer::handleTimezone() {
  if (!server->hasArg("offsetQ")) {
    server->send(400, "text/plain", "Missing offsetQ");
    return;
  }
  const int q = atoi(server->arg("offsetQ").c_str());
  if (q < 0 || q > Settings::kUtcOffsetMax) {
    server->send(400, "text/plain", "offsetQ must be 0–104 (UTC−12 to UTC+14, 15 min steps)");
    return;
  }
  settings.clockUtcOffsetQ = static_cast<uint8_t>(q);
  settings.clockHasBeenSynced = Settings::kClockTzManual;
  settings.save();
  LOG_INF("XFER", "Timezone set to q=%d", q);
  server->send(200, "text/plain", "OK");
}

void FileTransferServer::handleFileList() const {
  std::string path = server->hasArg("path") ? server->arg("path").c_str() : "/";
  if (path.empty()) {
    path = "/";
  }

  HalFile dir = Storage.open(path.c_str());
  if (!dir || !dir.isDirectory()) {
    server->send(404, "application/json", "[]");
    return;
  }

  std::string json;
  json.reserve(1024);
  json.push_back('[');
  bool first = true;
  size_t listed = 0;
  char name[HalFile::kMaxNameBytes];
  for (HalFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
    if (listed >= xfer::kMaxListEntries) {
      break;
    }
    if (file.getName(name, sizeof(name)) == 0) {
      LOG_ERR("XFER", "Skipping file with unreadable name");
      continue;
    }
    if (xfer::isProtectedPath(name) || xfer::isPartialName(name)) {
      continue;
    }
    if (!first) {
      json.push_back(',');
    }
    first = false;
    ++listed;
    json += "{\"name\":\"";
    xfer::appendJsonEscaped(json, name);
    json += "\",\"size\":";
    json += std::to_string(file.isDirectory() ? 0 : file.fileSize());
    json += ",\"isDirectory\":";
    json += file.isDirectory() ? "true" : "false";
    json += "}";
  }
  json.push_back(']');
  server->send(200, "application/json", json.c_str());
}

void FileTransferServer::handleDownload() const {
  if (!server->hasArg("path")) {
    server->send(400, "text/plain", "Missing path");
    return;
  }
  const std::string path = server->arg("path").c_str();
  if (xfer::isProtectedPath(path.c_str())) {
    server->send(403, "text/plain", "Protected file");
    return;
  }

  HalFile file;
  if (!Storage.openFileForRead("XFER", path.c_str(), file)) {
    server->send(404, "text/plain", "File not found");
    return;
  }

  std::string header = "attachment; filename=\"";
  header += xfer::basenameOf(path.c_str());
  header += '"';
  server->sendHeader("Content-Disposition", header.c_str());
  if (!server->beginStream(200, "application/octet-stream", file.fileSize64())) {
    return;
  }

  constexpr size_t kChunkSize = 16384;
  auto buffer = makeUniqueNoThrow<uint8_t[]>(kChunkSize);
  if (!buffer) {
    LOG_ERR("XFER", "OOM: download buffer");
    return;
  }
  int n;
  while ((n = file.read(buffer.get(), kChunkSize)) > 0) {
    if (!server->writeRaw(buffer.get(), static_cast<size_t>(n))) {
      break;
    }
    xfer::pumpNetwork();
  }
}

void FileTransferServer::handleMkdir() const {
  if (!server->hasArg("name")) {
    server->send(400, "text/plain", "Missing name");
    return;
  }
  const std::string parent = server->hasArg("path") ? server->arg("path").c_str() : "/";
  const std::string name = server->arg("name").c_str();
  const std::string full = xfer::joinPath(parent.c_str(), name.c_str());
  if (Storage.mkdir(full.c_str())) {
    server->send(200, "text/plain", "OK");
  } else {
    server->send(500, "text/plain", "Could not create folder");
  }
}

void FileTransferServer::handleRename() const {
  if (!server->hasArg("path") || !server->hasArg("name")) {
    server->send(400, "text/plain", "Missing path or name");
    return;
  }
  const std::string oldPath = server->arg("path").c_str();
  const std::string newName = server->arg("name").c_str();
  if (xfer::isProtectedPath(oldPath.c_str())) {
    server->send(403, "text/plain", "Protected file");
    return;
  }
  const std::string dir = xfer::dirnameOf(oldPath.c_str());
  const std::string newPath = xfer::joinPath(dir.c_str(), newName.c_str());
  if (Storage.rename(oldPath.c_str(), newPath.c_str())) {
    BookCache::removeFor(oldPath.c_str());
    server->send(200, "text/plain", "OK");
  } else {
    server->send(500, "text/plain", "Rename failed");
  }
}

void FileTransferServer::handleMove() const {
  if (!server->hasArg("path") || !server->hasArg("dest")) {
    server->send(400, "text/plain", "Missing path or dest");
    return;
  }
  const std::string oldPath = server->arg("path").c_str();
  const std::string dest = server->arg("dest").c_str();
  if (xfer::isProtectedPath(oldPath.c_str())) {
    server->send(403, "text/plain", "Protected file");
    return;
  }
  const std::string newPath = xfer::joinPath(dest.c_str(), xfer::basenameOf(oldPath.c_str()));
  if (Storage.rename(oldPath.c_str(), newPath.c_str())) {
    BookCache::removeFor(oldPath.c_str());
    server->send(200, "text/plain", "OK");
  } else {
    server->send(500, "text/plain", "Move failed");
  }
}

void FileTransferServer::handleDelete() const {
  if (!server->hasArg("path")) {
    server->send(400, "text/plain", "Missing path");
    return;
  }
  const std::string path = server->arg("path").c_str();
  if (path.empty() || path == "/") {
    server->send(403, "text/plain", "Cannot delete root");
    return;
  }
  if (xfer::isProtectedPath(path.c_str())) {
    server->send(403, "text/plain", "Protected file");
    return;
  }
  HalFile file = Storage.open(path.c_str());
  const bool isDir = file && file.isDirectory();
  file = HalFile();  // close before remove/rmdir
  bool ok = false;
  if (isDir) {
    ok = xfer::deleteDirContents(path.c_str()) && Storage.rmdir(path.c_str());
  } else if (Storage.remove(path.c_str())) {
    BookCache::removeFor(path.c_str());
    ok = true;
  }
  if (ok) {
    LOG_INF("XFER", "Deleted %s", path.c_str());
    server->send(200, "text/plain", "OK");
  } else {
    LOG_ERR("XFER", "Delete failed: %s", path.c_str());
    server->send(500, "text/plain", isDir ? "Could not delete folder" : "Delete failed");
  }
}

void FileTransferServer::handleFonts() const {
  ReadingFont::migrate();
  HalFile dir = Storage.open(ReadingFont::kDir);
  std::string json;
  json.reserve(768);
  json.push_back('[');
  bool first = true;
  if (dir && dir.isDirectory()) {
    char name[HalFile::kMaxNameBytes];
    size_t listed = 0;
    for (HalFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
      if (listed >= 32) {
        break;
      }
      if (file.isDirectory() || file.getName(name, sizeof(name)) == 0 || !ReadingFont::isFontFilename(name)) {
        continue;
      }
      if (!first) {
        json.push_back(',');
      }
      first = false;
      ++listed;
      json += "{\"name\":\"";
      xfer::appendJsonEscaped(json, name);
      json += "\",\"size\":";
      json += std::to_string(file.fileSize());
      json += ",\"active\":";
      json += (settings.fontFile[0] && strcmp(name, settings.fontFile) == 0) ? "true" : "false";
      json += "}";
    }
  }
  json.push_back(']');
  server->send(200, "application/json", json.c_str());
}

void FileTransferServer::handleFontSelect() {
  if (!server->hasArg("name")) {
    server->send(400, "text/plain", "Missing name");
    return;
  }
  if (!ReadingFont::setActive(server->arg("name").c_str())) {
    server->send(404, "text/plain", "Font not found");
    return;
  }
  server->send(200, "text/plain", "OK");
}

void FileTransferServer::handleFontDelete() {
  if (!server->hasArg("name")) {
    server->send(400, "text/plain", "Missing name");
    return;
  }
  char fileName[ReadingFont::kMaxFileName + 1];
  if (!ReadingFont::copyFilename(fileName, sizeof(fileName), server->arg("name").c_str())) {
    server->send(400, "text/plain", "Bad name");
    return;
  }
  char path[192];
  ReadingFont::makePath(path, sizeof(path), fileName);
  if (!Storage.exists(path)) {
    server->send(404, "text/plain", "Font not found");
    return;
  }
  if (!Storage.remove(path)) {
    server->send(500, "text/plain", "Delete failed");
    return;
  }
  if (strcmp(settings.fontFile, fileName) == 0) {
    settings.fontFile[0] = '\0';
    settings.save();
  }
  LOG_INF("XFER", "Deleted font %s", fileName);
  server->send(200, "text/plain", "OK");
}

void FileTransferServer::handleNotFound() const { server->send(404, "text/plain", "Not found"); }
