#include "network/FileTransferServer.h"

#include <HalClock.h>
#include <HalStorage.h>
#include <HalTime.h>
#include <Logging.h>
#include <Memory.h>
#include <TtcUtil.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <mdns.h>

#include <cstdio>
#include <cstring>
#include <strings.h>
#include <vector>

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

namespace {

bool parseIntRange(const char* s, const int minVal, const int maxVal, int& out) {
  if (!s || s[0] == '\0') {
    return false;
  }
  const char* p = s;
  bool neg = false;
  if (*p == '-') {
    if (minVal >= 0) {
      return false;
    }
    neg = true;
    ++p;
  }
  uint64_t mag = 0;
  if (!xfer::parseU64(p, mag)) {
    return false;
  }
  int64_t val = 0;
  if (neg) {
    if (mag > 2147483648ull) {
      return false;
    }
    val = -static_cast<int64_t>(mag);
  } else {
    if (mag > 2147483647ull) {
      return false;
    }
    val = static_cast<int64_t>(mag);
  }
  if (val < minVal || val > maxVal) {
    return false;
  }
  out = static_cast<int>(val);
  return true;
}

int daysInMonth(const int year, const int month) {
  static constexpr uint8_t kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12) {
    return 0;
  }
  if (month == 2) {
    const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    return leap ? 29 : 28;
  }
  return kDays[month - 1];
}

std::string stripDefaultHttpPort(const std::string& host) {
  if (host.size() > 3 && host.compare(host.size() - 3, 3, ":80") == 0) {
    return host.substr(0, host.size() - 3);
  }
  return host;
}

bool isValidHostAuthority(const std::string& auth) {
  if (auth.empty()) {
    return false;
  }
  for (const char c : auth) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (uc <= 0x20 || uc == 0x7F || c == '/' || c == '\\' || c == '@' || c == '?' || c == '#') {
      return false;
    }
  }
  return true;
}

std::string sanitizeDispositionName(const char* raw) {
  std::string out;
  if (!raw) {
    return "download";
  }
  out.reserve(strlen(raw));
  for (const char* p = raw; *p; ++p) {
    const unsigned char uc = static_cast<unsigned char>(*p);
    if (uc < 0x20 || uc == 0x7F || *p == '"' || *p == '\\') {
      out.push_back('_');
    } else {
      out.push_back(*p);
    }
  }
  if (out.empty()) {
    return "download";
  }
  return out;
}

}  // namespace

FileTransferServer::FileTransferServer() = default;
FileTransferServer::~FileTransferServer() { stop(); }

bool FileTransferServer::begin() {
  // Keep SD log writes buffered in RAM for the whole transfer session so
  // [XFER] log lines never thrash SdFat's sector cache or touch /.yomu/log.txt
  // during uploads.
  sdlog::setDeferred(true);

  server = makeUniqueNoThrow<HttpServer>(80);
  if (!server) {
    sdlog::setDeferred(false);
    LOG_ERR("XFER", "OOM: HttpServer");
    return false;
  }

  static const char* kCollectedHeaders[] = {"Host",         "Origin",          "Sec-Fetch-Site",
                                            "X-File-Path",  "X-File-Name",     "X-Upload-Offset",
                                            "X-Upload-Total", "X-Chunk-Crc",   "X-Upload-Crc"};
  server->collectHeaders(kCollectedHeaders, sizeof(kCollectedHeaders) / sizeof(kCollectedHeaders[0]));

  installUploadHandler();

  server->on("/", HttpMethod::Get, [this]() { handleRoot(); });
  server->on("/api/status", HttpMethod::Get, [this]() { handleStatus(); });
  server->on("/api/time", HttpMethod::Post, [this]() { handleTime(); });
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
    sdlog::setDeferred(false);
    return false;
  }

  // 4 KB persistent upload write-coalescing buffer; freed in stop().
  upload.writeBuffer = makeUniqueNoThrow<uint8_t[]>(UploadState::kWriteBufferSize);
  if (!upload.writeBuffer) {
    LOG_ERR("XFER", "OOM: upload write buffer (%u bytes), using unbuffered writes",
            static_cast<unsigned>(UploadState::kWriteBufferSize));
  }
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
  upload.writeBuffer.reset();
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
  LOG_INF("XFER", "Server stopped");
}

void FileTransferServer::handleClient() {
  if (server && wifiManager.isConnected()) {
    server->handleClient();
  }
}

bool FileTransferServer::isSameOrigin() const {
  if (server->hasHeader("Sec-Fetch-Site")) {
    const std::string sfs = server->header("Sec-Fetch-Site");
    if (strcasecmp(sfs.c_str(), "cross-site") == 0) {
      return false;
    }
  }
  if (server->hasHeader("Origin")) {
    const std::string origin = server->header("Origin");
    if (origin.size() <= 7 || strncasecmp(origin.c_str(), "http://", 7) != 0) {
      return false;
    }
    if (!server->hasHeader("Host")) {
      return false;
    }
    const std::string originHost = stripDefaultHttpPort(origin.substr(7));
    const std::string reqHost = stripDefaultHttpPort(server->header("Host"));
    if (!isValidHostAuthority(originHost) || !isValidHostAuthority(reqHost)) {
      return false;
    }
    if (strcasecmp(originHost.c_str(), reqHost.c_str()) != 0) {
      return false;
    }
  }
  return true;
}

void FileTransferServer::handleRoot() const {
  server->sendHeader("Content-Encoding", "gzip");
  server->sendHeader("Cache-Control", "no-store");
  server->sendBytes(200, "text/html; charset=utf-8", kFileManagerPageGz, kFileManagerPageGzLen);
}

void FileTransferServer::handleStatus() const {
  const std::string ip = wifiManager.localIP();
  const std::string ssid = wifiManager.ssid();
  std::string json;
  json.reserve(320);
  json += "{\"version\":\"";
  xfer::appendJsonEscaped(json, YOMU_VERSION);
  json += "\",\"ip\":\"";
  xfer::appendJsonEscaped(json, ip.c_str());
  json += "\",\"ssid\":\"";
  xfer::appendJsonEscaped(json, ssid.c_str());
  char tail[160];
  snprintf(tail, sizeof(tail),
           "\",\"freeHeap\":%lu,\"uptime\":%lu,\"utcOffsetQ\":%u,\"tzManual\":%s,\"rtc\":%s}",
           static_cast<unsigned long>(esp_get_free_heap_size()), static_cast<unsigned long>(millis() / 1000),
           static_cast<unsigned>(settings.clockUtcOffsetQ),
           settings.clockHasBeenSynced == Settings::kClockTzManual ? "true" : "false",
           halClock.isAvailable() ? "true" : "false");
  json += tail;
  server->send(200, "application/json", json.c_str());
}

void FileTransferServer::handleTime() {
  if (!isSameOrigin()) {
    server->send(403, "application/json", "{\"ok\":false,\"error\":\"Cross-origin request rejected\"}");
    return;
  }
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
    if (!parseIntRange(server->arg("h").c_str(), 0, 23, hour) ||
        !parseIntRange(server->arg("m").c_str(), 0, 59, minute) ||
        !parseIntRange(server->arg("s").c_str(), 0, 59, second)) {
      server->send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid UTC time\"}");
      return;
    }
    if (server->hasArg("y") && !parseIntRange(server->arg("y").c_str(), 2020, 2099, year)) {
      server->send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid year\"}");
      return;
    }
    if (server->hasArg("mo") && !parseIntRange(server->arg("mo").c_str(), 1, 12, month)) {
      server->send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid month\"}");
      return;
    }
    const int maxDay = daysInMonth(year, month);
    if (server->hasArg("d") && !parseIntRange(server->arg("d").c_str(), 1, maxDay, day)) {
      server->send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid day\"}");
      return;
    }
  }

  uint8_t newOffsetQ = settings.clockUtcOffsetQ;
  uint8_t newTzMode = settings.clockHasBeenSynced;
  if (hasOffset) {
    int q = 0;
    if (!parseIntRange(server->arg("offsetQ").c_str(), 0, Settings::kUtcOffsetMax, q)) {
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

void FileTransferServer::handleFileList() const {
  std::string rawPath = server->hasArg("path") ? server->arg("path") : "/";
  if (rawPath.empty()) {
    rawPath = "/";
  }
  std::string path;
  if (!xfer::normalizeUserPath(rawPath, path, /*allowRoot=*/true) || xfer::isProtectedPath(path.c_str())) {
    server->send(xfer::isProtectedPath(rawPath.c_str()) ? 403 : 400, "application/json", "[]");
    return;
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
  char sizeBuf[24];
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
    const bool isDir = file.isDirectory();
    snprintf(sizeBuf, sizeof(sizeBuf), "%llu", static_cast<unsigned long long>(isDir ? 0ull : file.fileSize64()));
    json += "{\"name\":\"";
    xfer::appendJsonEscaped(json, name);
    json += "\",\"size\":";
    json += sizeBuf;
    json += ",\"isDirectory\":";
    json += isDir ? "true" : "false";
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
  const std::string rawPath = server->arg("path");
  std::string path;
  if (!xfer::normalizeUserPath(rawPath, path, /*allowRoot=*/false) || xfer::isProtectedPath(path.c_str())) {
    server->send(xfer::isProtectedPath(rawPath.c_str()) ? 403 : 400, "text/plain",
                 xfer::isProtectedPath(rawPath.c_str()) ? "Protected file" : "Bad path");
    return;
  }

  HalFile file;
  if (!Storage.openFileForRead("XFER", path.c_str(), file)) {
    server->send(404, "text/plain", "File not found");
    return;
  }
  if (file.isDirectory()) {
    server->send(400, "text/plain", "Cannot download directory");
    return;
  }

  // 16 KB (or 4 KB fallback) transient download buffer; too large for stack.
  size_t chunkSize = 16384;
  auto buffer = makeUniqueNoThrow<uint8_t[]>(chunkSize);
  if (!buffer) {
    chunkSize = 4096;
    buffer = makeUniqueNoThrow<uint8_t[]>(chunkSize);
  }
  if (!buffer) {
    LOG_ERR("XFER", "OOM: download buffer (%u bytes)", static_cast<unsigned>(chunkSize));
    server->send(500, "text/plain", "Out of memory");
    return;
  }

  std::string header = "attachment; filename=\"";
  header += sanitizeDispositionName(xfer::basenameOf(path.c_str()));
  header += '"';
  server->sendHeader("Content-Disposition", header.c_str());
  if (!server->beginStream(200, "application/octet-stream", file.fileSize64())) {
    return;
  }

  int n;
  while ((n = file.read(buffer.get(), chunkSize)) > 0) {
    if (!server->writeRaw(buffer.get(), static_cast<size_t>(n))) {
      break;
    }
    xfer::pumpNetwork();
  }
}

void FileTransferServer::handleMkdir() const {
  if (!isSameOrigin()) {
    server->send(403, "text/plain", "Forbidden");
    return;
  }
  if (!server->hasArg("name")) {
    server->send(400, "text/plain", "Missing name");
    return;
  }
  std::string rawParent = server->hasArg("path") ? server->arg("path") : "/";
  if (rawParent.empty()) {
    rawParent = "/";
  }
  const std::string name = server->arg("name");
  std::string parent;
  if (!xfer::normalizeUserPath(rawParent, parent, /*allowRoot=*/true) || xfer::isProtectedPath(parent.c_str())) {
    server->send(xfer::isProtectedPath(rawParent.c_str()) ? 403 : 400, "text/plain", "Bad path");
    return;
  }
  if (!xfer::isValidSegment(name.data(), name.size())) {
    server->send(xfer::isProtectedPath(name.c_str()) ? 403 : 400, "text/plain", "Invalid folder name");
    return;
  }
  std::string full;
  if (!xfer::normalizeUserPath(xfer::joinPath(parent.c_str(), name.c_str()), full, /*allowRoot=*/false) ||
      xfer::isProtectedPath(full.c_str())) {
    server->send(400, "text/plain", "Bad path");
    return;
  }
  if (Storage.mkdir(full.c_str())) {
    server->send(200, "text/plain", "OK");
  } else {
    server->send(500, "text/plain", "Could not create folder");
  }
}

void FileTransferServer::handleRename() const {
  if (!isSameOrigin()) {
    server->send(403, "text/plain", "Forbidden");
    return;
  }
  if (!server->hasArg("path") || !server->hasArg("name")) {
    server->send(400, "text/plain", "Missing path or name");
    return;
  }
  const std::string rawOldPath = server->arg("path");
  const std::string newName = server->arg("name");
  std::string oldPath;
  if (!xfer::normalizeUserPath(rawOldPath, oldPath, /*allowRoot=*/false) || xfer::isProtectedPath(oldPath.c_str())) {
    server->send(xfer::isProtectedPath(rawOldPath.c_str()) ? 403 : 400, "text/plain",
                 xfer::isProtectedPath(rawOldPath.c_str()) ? "Protected file" : "Bad path");
    return;
  }
  if (!xfer::isValidSegment(newName.data(), newName.size())) {
    server->send(xfer::isProtectedPath(newName.c_str()) ? 403 : 400, "text/plain", "Invalid name");
    return;
  }
  const std::string dir = xfer::dirnameOf(oldPath.c_str());
  std::string newPath;
  if (!xfer::normalizeUserPath(xfer::joinPath(dir.c_str(), newName.c_str()), newPath, /*allowRoot=*/false) ||
      xfer::isProtectedPath(newPath.c_str())) {
    server->send(400, "text/plain", "Bad destination");
    return;
  }
  if (Storage.rename(oldPath.c_str(), newPath.c_str())) {
    BookCache::removeFor(oldPath.c_str());
    server->send(200, "text/plain", "OK");
  } else {
    server->send(500, "text/plain", "Rename failed");
  }
}

void FileTransferServer::handleMove() const {
  if (!isSameOrigin()) {
    server->send(403, "text/plain", "Forbidden");
    return;
  }
  if (!server->hasArg("path") || !server->hasArg("dest")) {
    server->send(400, "text/plain", "Missing path or dest");
    return;
  }
  const std::string rawOldPath = server->arg("path");
  const std::string rawDest = server->arg("dest");
  std::string oldPath;
  if (!xfer::normalizeUserPath(rawOldPath, oldPath, /*allowRoot=*/false) || xfer::isProtectedPath(oldPath.c_str())) {
    server->send(xfer::isProtectedPath(rawOldPath.c_str()) ? 403 : 400, "text/plain",
                 xfer::isProtectedPath(rawOldPath.c_str()) ? "Protected file" : "Bad path");
    return;
  }
  std::string dest;
  if (!xfer::normalizeUserPath(rawDest, dest, /*allowRoot=*/true) || xfer::isProtectedPath(dest.c_str())) {
    server->send(xfer::isProtectedPath(rawDest.c_str()) ? 403 : 400, "text/plain", "Invalid destination");
    return;
  }
  if (dest == oldPath ||
      (dest.size() > oldPath.size() && dest.compare(0, oldPath.size(), oldPath) == 0 && dest[oldPath.size()] == '/')) {
    server->send(400, "text/plain", "Cannot move into itself");
    return;
  }
  {
    HalFile destDir = Storage.open(dest.c_str());
    if (!destDir || !destDir.isDirectory()) {
      server->send(400, "text/plain", "Destination folder not found");
      return;
    }
  }
  std::string newPath;
  if (!xfer::normalizeUserPath(xfer::joinPath(dest.c_str(), xfer::basenameOf(oldPath.c_str())), newPath,
                               /*allowRoot=*/false) ||
      xfer::isProtectedPath(newPath.c_str())) {
    server->send(400, "text/plain", "Invalid destination");
    return;
  }
  if (Storage.rename(oldPath.c_str(), newPath.c_str())) {
    BookCache::removeFor(oldPath.c_str());
    server->send(200, "text/plain", "OK");
  } else {
    server->send(500, "text/plain", "Move failed");
  }
}

void FileTransferServer::handleDelete() const {
  if (!isSameOrigin()) {
    server->send(403, "text/plain", "Forbidden");
    return;
  }
  if (!server->hasArg("path")) {
    server->send(400, "text/plain", "Missing path");
    return;
  }
  const std::string rawPath = server->arg("path");
  if (rawPath == "/") {
    server->send(403, "text/plain", "Cannot delete root");
    return;
  }
  std::string path;
  if (!xfer::normalizeUserPath(rawPath, path, /*allowRoot=*/false) || xfer::isProtectedPath(path.c_str())) {
    server->send(xfer::isProtectedPath(rawPath.c_str()) ? 403 : 400, "text/plain",
                 xfer::isProtectedPath(rawPath.c_str()) ? "Protected file" : "Bad path");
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
  struct FontFile {
    std::string name;
    uint64_t size;
  };
  std::vector<FontFile> files;
  files.reserve(32);
  {
    HalFile dir = Storage.open(ReadingFont::kDir);
    if (dir && dir.isDirectory()) {
      char name[HalFile::kMaxNameBytes];
      for (HalFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
        if (files.size() >= 32) {
          break;
        }
        if (file.isDirectory() || file.getName(name, sizeof(name)) == 0 || !ReadingFont::isFontFilename(name)) {
          continue;
        }
        files.push_back({std::string(name), file.fileSize64()});
      }
    }
  }

  std::string json;
  json.reserve(1024);
  json.push_back('[');
  bool first = true;
  size_t listed = 0;
  constexpr size_t kMaxEntries = 64;
  auto faces = makeUniqueNoThrow<ttc::FaceEntry[]>(ttc::kMaxInspectFaces);

  auto appendEntry = [&](const char* fileName, const uint8_t faceIdx, const char* label, const uint64_t size) {
    if (!first) {
      json.push_back(',');
    }
    first = false;
    ++listed;
    char sizeBuf[24];
    char faceBuf[8];
    snprintf(sizeBuf, sizeof(sizeBuf), "%llu", static_cast<unsigned long long>(size));
    snprintf(faceBuf, sizeof(faceBuf), "%u", static_cast<unsigned>(faceIdx));
    const bool active =
        settings.fontFile[0] && strcmp(fileName, settings.fontFile) == 0 && settings.fontFaceIndex == faceIdx;
    json += "{\"name\":\"";
    xfer::appendJsonEscaped(json, fileName);
    json += "\",\"face\":";
    json += faceBuf;
    json += ",\"label\":\"";
    xfer::appendJsonEscaped(json, label);
    json += "\",\"size\":";
    json += sizeBuf;
    json += ",\"active\":";
    json += active ? "true" : "false";
    json += "}";
  };

  for (const auto& f : files) {
    if (listed >= kMaxEntries) {
      break;
    }
    char path[192];
    ReadingFont::makePath(path, sizeof(path), f.name.c_str());
    const int nFaces = faces ? ttc::inspectCollection(path, faces.get(), ttc::kMaxInspectFaces) : 0;
    if (nFaces > 1) {
      for (int i = 0; i < nFaces && listed < kMaxEntries; ++i) {
        char lbl[96];
        if (faces[i].name[0]) {
          snprintf(lbl, sizeof(lbl), "%s #%u", faces[i].name, faces[i].index);
        } else {
          snprintf(lbl, sizeof(lbl), "%s #%u", f.name.c_str(), faces[i].index);
        }
        appendEntry(f.name.c_str(), faces[i].index, lbl, f.size);
      }
    } else if (nFaces == 1) {
      const char* lbl = faces[0].name[0] ? faces[0].name : f.name.c_str();
      appendEntry(f.name.c_str(), faces[0].index, lbl, f.size);
    } else {
      appendEntry(f.name.c_str(), 0, f.name.c_str(), f.size);
    }
  }
  json.push_back(']');
  server->send(200, "application/json", json.c_str());
}

void FileTransferServer::handleFontSelect() {
  if (!isSameOrigin()) {
    server->send(403, "text/plain", "Forbidden");
    return;
  }
  if (!server->hasArg("name")) {
    server->send(400, "text/plain", "Missing name");
    return;
  }
  const std::string rawName = server->arg("name");
  if (!xfer::isValidSegment(rawName.data(), rawName.size())) {
    server->send(400, "text/plain", "Bad name");
    return;
  }
  int faceIdx = 0;
  if (server->hasArg("face")) {
    const std::string rawFace = server->arg("face");
    if (!parseIntRange(rawFace.c_str(), 0, 255, faceIdx)) {
      server->send(400, "text/plain", "Bad face");
      return;
    }
  }
  if (!ReadingFont::setActive(rawName.c_str(), static_cast<uint8_t>(faceIdx))) {
    server->send(404, "text/plain", "Font not found");
    return;
  }
  server->send(200, "text/plain", "OK");
}

void FileTransferServer::handleFontDelete() {
  if (!isSameOrigin()) {
    server->send(403, "text/plain", "Forbidden");
    return;
  }
  if (!server->hasArg("name")) {
    server->send(400, "text/plain", "Missing name");
    return;
  }
  const std::string rawName = server->arg("name");
  char fileName[ReadingFont::kMaxFileName + 1];
  if (!xfer::isValidSegment(rawName.data(), rawName.size()) ||
      !ReadingFont::copyFilename(fileName, sizeof(fileName), rawName.c_str())) {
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
    settings.fontFaceIndex = 0;
    settings.save();
  }
  LOG_INF("XFER", "Deleted font %s", fileName);
  server->send(200, "text/plain", "OK");
}

void FileTransferServer::handleNotFound() const { server->send(404, "text/plain", "Not found"); }
