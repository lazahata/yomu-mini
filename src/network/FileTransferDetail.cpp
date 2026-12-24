#include "network/FileTransferDetail.h"

#include <HalStorage.h>
#include <HalTime.h>
#include <Logging.h>
#include <Memory.h>
#include <esp_rom_crc.h>
#include <lwip/sockets.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <vector>

#include "app/BookCache.h"
#include "app/ReadingFont.h"

namespace xfer {

namespace {

constexpr size_t kMaxSegmentBytes = 255;
constexpr size_t kMaxNormalizedPathBytes = 512;

bool isFatIllegalChar(const char c) {
  return c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|';
}

bool isSystemVolumeInfo(const char* seg, const size_t len) {
  constexpr char kSvi[] = "System Volume Information";
  constexpr size_t kSviLen = sizeof(kSvi) - 1;
  return len == kSviLen && strncasecmp(seg, kSvi, kSviLen) == 0;
}

bool deleteDirContentsImpl(const char* path, const int depth) {
  if (depth >= kMaxDeleteDepth) {
    LOG_ERR("XFER", "Delete recursion limit exceeded at %s", path ? path : "");
    return false;
  }
  std::vector<std::string> files;
  std::vector<std::string> dirs;
  files.reserve(32);
  dirs.reserve(8);
  {
    HalFile dir = Storage.open(path);
    if (!dir || !dir.isDirectory()) {
      return false;
    }
    // 768 B (kMaxNameBytes) filename scratch; kept off the recursive stack.
    auto name = makeUniqueNoThrow<char[]>(HalFile::kMaxNameBytes);
    if (!name) {
      LOG_ERR("XFER", "OOM: delete name (%u bytes)", static_cast<unsigned>(HalFile::kMaxNameBytes));
      return false;
    }
    for (HalFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
      if (file.getName(name.get(), HalFile::kMaxNameBytes) == 0) {
        LOG_ERR("XFER", "Unreadable name in %s", path);
        return false;
      }
      if (file.isDirectory()) {
        dirs.emplace_back(name.get());
      } else {
        files.emplace_back(name.get());
      }
    }
  }
  for (const auto& name : files) {
    pumpNetwork();
    const std::string full = joinPath(path, name.c_str());
    if (!Storage.remove(full.c_str())) {
      LOG_ERR("XFER", "Failed to remove %s", full.c_str());
      return false;
    }
    BookCache::removeFor(full.c_str());
  }
  files.clear();
  files.shrink_to_fit();

  for (const auto& name : dirs) {
    pumpNetwork();
    const std::string full = joinPath(path, name.c_str());
    if (!deleteDirContentsImpl(full.c_str(), depth + 1) || !Storage.rmdir(full.c_str())) {
      LOG_ERR("XFER", "Failed to remove dir %s", full.c_str());
      return false;
    }
  }
  return true;
}

}  // namespace

// Appends `s` to `out`, escaping '"', '\', and ASCII control chars (< 0x20) as \u00XX.
void appendJsonEscaped(std::string& out, const char* s) {
  if (!s) {
    return;
  }
  for (const char* p = s; *p; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(*p);
    } else if (c < 0x20) {
      char esc[7];
      snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned>(c));
      out += esc;
    } else {
      out.push_back(*p);
    }
  }
}

std::string joinPath(const char* dir, const char* name) {
  if (!dir || dir[0] == '\0' || (dir[0] == '/' && dir[1] == '\0')) {
    std::string out = "/";
    out += name ? name : "";
    return out;
  }
  std::string out = dir;
  if (out.back() != '/') {
    out += '/';
  }
  out += name ? name : "";
  return out;
}

// Directory portion of `path` (parent folder). "/" if path has no parent.
std::string dirnameOf(const char* path) {
  const char* slash = strrchr(path, '/');
  if (!slash || slash == path) {
    return "/";
  }
  return std::string(path, static_cast<size_t>(slash - path));
}

// Final path segment (file/folder name) of `path`.
const char* basenameOf(const char* path) {
  const char* slash = strrchr(path, '/');
  return slash ? slash + 1 : path;
}

bool isValidSegment(const char* seg, const size_t len) {
  if (!seg || len == 0 || len > kMaxSegmentBytes) {
    return false;
  }
  if (seg[0] == '.') {
    return false;
  }
  if (seg[len - 1] == ' ' || seg[len - 1] == '.') {
    return false;
  }
  for (size_t i = 0; i < len; ++i) {
    const unsigned char c = static_cast<unsigned char>(seg[i]);
    if (c < 0x20 || c == 0x7F || isFatIllegalChar(seg[i])) {
      return false;
    }
  }
  if (isPartialName(seg, len) || isSystemVolumeInfo(seg, len)) {
    return false;
  }
  return true;
}

bool isValidSegment(const char* seg) { return seg && isValidSegment(seg, strlen(seg)); }

bool normalizeUserPath(const char* raw, const size_t len, std::string& out, const bool allowRoot) {
  out.clear();
  if (!raw || len == 0 || len > kMaxNormalizedPathBytes) {
    return false;
  }
  for (size_t i = 0; i < len; ++i) {
    const unsigned char c = static_cast<unsigned char>(raw[i]);
    if (c < 0x20 || c == 0x7F || raw[i] == '\\') {
      return false;
    }
  }
  if (len == 1 && raw[0] == '/') {
    if (!allowRoot) {
      return false;
    }
    out = "/";
    return true;
  }
  // Reject trailing slash (other than "/" handled above).
  if (raw[len - 1] == '/') {
    return false;
  }
  size_t pos = raw[0] == '/' ? 1 : 0;
  std::string normalized;
  normalized.reserve(len + 1);
  while (pos < len) {
    const char* slash = static_cast<const char*>(memchr(raw + pos, '/', len - pos));
    const size_t segLen = slash ? static_cast<size_t>(slash - (raw + pos)) : (len - pos);
    // Empty segment catches duplicate slashes ("//").
    if (!isValidSegment(raw + pos, segLen)) {
      return false;
    }
    normalized.push_back('/');
    normalized.append(raw + pos, segLen);
    if (!slash) {
      break;
    }
    pos += segLen + 1;
  }
  if (normalized.empty() || normalized.size() > kMaxNormalizedPathBytes) {
    return false;
  }
  out = std::move(normalized);
  return true;
}

bool normalizeUserPath(const char* raw, std::string& out, const bool allowRoot) {
  if (!raw) {
    out.clear();
    return false;
  }
  return normalizeUserPath(raw, strlen(raw), out, allowRoot);
}

bool normalizeUserPath(const std::string& raw, std::string& out, const bool allowRoot) {
  return normalizeUserPath(raw.data(), raw.size(), out, allowRoot);
}

bool isProtectedPath(const char* path) {
  if (!path || path[0] == '\0') {
    return true;
  }
  if (strchr(path, '\\') != nullptr) {
    return true;
  }
  const char* p = path;
  while (*p) {
    while (*p == '/') {
      ++p;
    }
    if (*p == '\0') {
      break;
    }
    const char* slash = strchr(p, '/');
    const size_t segLen = slash ? static_cast<size_t>(slash - p) : strlen(p);
    if (p[0] == '.' || isSystemVolumeInfo(p, segLen)) {
      return true;
    }
    if (!slash) {
      break;
    }
    p = slash + 1;
  }
  return false;
}

bool isPartialName(const char* name, const size_t n) {
  if (!name) {
    return false;
  }
  return endsWithIgnoreCase(name, n, ".partial") || endsWithIgnoreCase(name, n, ".partial.meta") ||
         endsWithIgnoreCase(name, n, ".partial.bak");
}

bool isPartialName(const char* name) { return name && isPartialName(name, strlen(name)); }

// Decimal only. Empty and any non-digit fail so a bad header cannot resume
// at the wrong place.
bool parseU64(const char* s, uint64_t& out) {
  if (!s || *s < '0' || *s > '9') {
    return false;
  }
  uint64_t n = 0;
  for (const char* p = s; *p; ++p) {
    if (*p < '0' || *p > '9') {
      return false;
    }
    const uint64_t digit = static_cast<uint64_t>(*p - '0');
    if (n > (UINT64_MAX - digit) / 10) {
      return false;
    }
    n = n * 10 + digit;
  }
  out = n;
  return true;
}

bool parseHexU32(const char* s, uint32_t& out) {
  if (!s || !s[0]) {
    return false;
  }
  uint32_t v = 0;
  int digits = 0;
  for (const char* p = s; *p; ++p) {
    uint32_t d = 0;
    if (*p >= '0' && *p <= '9') {
      d = static_cast<uint32_t>(*p - '0');
    } else if (*p >= 'a' && *p <= 'f') {
      d = static_cast<uint32_t>(*p - 'a' + 10);
    } else if (*p >= 'A' && *p <= 'F') {
      d = static_cast<uint32_t>(*p - 'A' + 10);
    } else {
      return false;
    }
    if (++digits > 8) {
      return false;
    }
    v = (v << 4) | d;
  }
  out = v;
  return digits > 0;
}

uint32_t crc32Update(uint32_t crc, const uint8_t* data, const size_t len) {
  if (!data || len == 0) {
    return crc;
  }
  return esp_rom_crc32_le(crc ^ 0xFFFFFFFFu, data, static_cast<uint32_t>(len)) ^ 0xFFFFFFFFu;
}

// Checks whether `tail` contains a ZIP End of Central Directory (PK\x05\x06) marker.
bool tailHasEocd(const uint8_t* tail, const uint32_t n) {
  if (n < 22) {
    return false;
  }
  for (int i = static_cast<int>(n) - 22; i >= 0; --i) {
    if (tail[i] == 0x50 && tail[i + 1] == 0x4b && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
      return true;
    }
  }
  return false;
}

bool endsWithIgnoreCase(const char* s, size_t n, const char* ext) {
  const size_t e = strlen(ext);
  if (n < e) {
    return false;
  }
  for (size_t i = 0; i < e; ++i) {
    char c = s[n - e + i];
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
    if (c != ext[i]) {
      return false;
    }
  }
  return true;
}

// Final path for an upload. Fonts always land in /.yomu/fonts.
bool resolveUploadDest(const char* dir, const char* name, std::string& dest) {
  dest.clear();
  if (!isValidSegment(name)) {
    return false;
  }
  std::string normDir = "/";
  if (dir && dir[0] != '\0' && !normalizeUserPath(dir, normDir, /*allowRoot=*/true)) {
    return false;
  }
  if (ReadingFont::isFontFilename(name)) {
    ReadingFont::migrate();
    char fileName[ReadingFont::kMaxFileName + 1];
    if (!ReadingFont::copyFilename(fileName, sizeof(fileName), name) || !isValidSegment(fileName)) {
      return false;
    }
    char path[192];
    ReadingFont::makePath(path, sizeof(path), fileName);
    dest = path;
    return true;
  }
  const std::string joined = joinPath(normDir.c_str(), name);
  if (!normalizeUserPath(joined, dest, /*allowRoot=*/false) || isProtectedPath(dest.c_str())) {
    dest.clear();
    return false;
  }
  return true;
}

void pumpNetwork() {
  feedLoopWDT();
  yield();
}

int recvSlice(const int fd, void* buf, const size_t len, const uint32_t idleTimeoutMs, const unsigned long reqStartMs,
              const uint32_t maxDurationMs) {
  if (fd < 0 || (!buf && len > 0)) {
    return -1;
  }
  const unsigned long idleStart = millis();
  for (;;) {
    pumpNetwork();
    const int n = recv(fd, buf, len, 0);
    if (n > 0) {
      return n;
    }
    if (n == 0) {
      return 0;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      const unsigned long now = millis();
      if (now - idleStart >= idleTimeoutMs) {
        return -1;
      }
      if (maxDurationMs > 0 && now - reqStartMs >= maxDurationMs) {
        return -1;
      }
      continue;
    }
    return -1;
  }
}

bool writeAll(const int fd, const uint8_t* data, const size_t len) {
  if (fd < 0 || (!data && len > 0)) {
    return false;
  }
  size_t off = 0;
  unsigned long lastProgressMs = millis();
  while (off < len) {
    pumpNetwork();
    const int n = send(fd, data + off, len - off, 0);
    if (n > 0) {
      off += static_cast<size_t>(n);
      lastProgressMs = millis();
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (millis() - lastProgressMs >= kUploadSocketTimeoutMs) {
        return false;
      }
      continue;
    }
    return false;
  }
  return true;
}

void gracefulClose(const int fd, const bool drainInput) {
  if (fd < 0) {
    return;
  }
  if (drainInput) {
    // Half-close write side first so the browser sees EOF on our error response
    // before we discard any remaining unread request body (avoids TCP RST).
    (void)shutdown(fd, SHUT_WR);
    const timeval shortTv{0, 50000};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &shortTv, sizeof(shortTv));
    uint8_t discard[256];
    const unsigned long startMs = millis();
    while (millis() - startMs < 500) {
      pumpNetwork();
      const int n = recv(fd, discard, sizeof(discard), 0);
      if (n == 0) {
        break;
      }
      if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
        break;
      }
    }
  }
  close(fd);
}

// Removes directory contents (including hidden files the file list hides), then
// the caller rmdirs `path`. Collects names first so we never mutate a directory
// while iterating it. Recurses up to kMaxDeleteDepth for nested folders.
bool deleteDirContents(const char* path) { return deleteDirContentsImpl(path, 0); }

}  // namespace xfer
