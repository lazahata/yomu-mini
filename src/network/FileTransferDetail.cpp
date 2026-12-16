#include "network/FileTransferDetail.h"

#include <HalStorage.h>
#include <HalTime.h>
#include <Logging.h>
#include <Memory.h>
#include <lwip/sockets.h>

#include <cerrno>
#include <cstring>
#include <vector>

#include "app/BookCache.h"
#include "app/ReadingFont.h"

namespace xfer {

// Appends `s` to `out`, escaping '"' and '\' so it stays valid inside a JSON string.
void appendJsonEscaped(std::string& out, const char* s) {
  for (const char* p = s; *p; ++p) {
    if (*p == '"' || *p == '\\') {
      out.push_back('\\');
    }
    out.push_back(*p);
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

bool isProtectedPath(const char* path) {
  const char* name = basenameOf(path);
  return name[0] == '.' || strcmp(name, "System Volume Information") == 0;
}

bool isPartialName(const char* name) {
  if (!name) {
    return false;
  }
  const size_t n = strlen(name);
  constexpr char kSuffix[] = ".partial";
  constexpr size_t kLen = sizeof(kSuffix) - 1;
  constexpr char kMeta[] = ".partial.meta";
  constexpr size_t kMetaLen = sizeof(kMeta) - 1;
  return (n >= kLen && memcmp(name + (n - kLen), kSuffix, kLen) == 0) ||
         (n >= kMetaLen && memcmp(name + (n - kMetaLen), kMeta, kMetaLen) == 0);
}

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
  static constexpr uint32_t kTbl[16] = {
      0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
      0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
  };
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    crc = (crc >> 4) ^ kTbl[crc & 0x0Fu];
    crc = (crc >> 4) ^ kTbl[crc & 0x0Fu];
  }
  return crc;
}

// The macOS save panel appends ".ttf" again when the suggested name already
// ends in it, so "Face.ttf" arrives as "Face.ttf.ttf".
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
  if (!name || name[0] == '\0' || strchr(name, '/') || strchr(name, '\\')) {
    return false;
  }
  if (ReadingFont::isFontFilename(name)) {
    ReadingFont::migrate();
    char fileName[ReadingFont::kMaxFileName + 1];
    if (!ReadingFont::copyFilename(fileName, sizeof(fileName), name)) {
      return false;
    }
    char path[192];
    ReadingFont::makePath(path, sizeof(path), fileName);
    dest = path;
    return true;
  }
  dest = joinPath(!dir || dir[0] == '\0' ? "/" : dir, name);
  return !dest.empty();
}

void pumpNetwork() {
  feedLoopWDT();
  yield();
}

bool writeAll(const int fd, const uint8_t* data, const size_t len) {
  if (fd < 0 || (!data && len > 0)) {
    return false;
  }
  size_t off = 0;
  while (off < len) {
    const int n = send(fd, data + off, len - off, 0);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) {
        continue;
      }
      return false;
    }
    off += static_cast<size_t>(n);
    pumpNetwork();
  }
  return true;
}

// Removes directory contents (including hidden files the file list hides), then
// the caller rmdirs `path`. Collects names first so we never mutate a directory
// while iterating it. Recurses only for nested folders.
bool deleteDirContents(const char* path) {
  std::vector<std::string> files;
  std::vector<std::string> dirs;
  files.reserve(32);
  dirs.reserve(8);
  {
    HalFile dir = Storage.open(path);
    if (!dir || !dir.isDirectory()) {
      return false;
    }
    auto name = makeUniqueNoThrow<char[]>(HalFile::kMaxNameBytes);
    if (!name) {
      LOG_ERR("XFER", "OOM: delete name");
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
  for (const auto& name : dirs) {
    pumpNetwork();
    const std::string full = joinPath(path, name.c_str());
    if (!deleteDirContents(full.c_str()) || !Storage.rmdir(full.c_str())) {
      LOG_ERR("XFER", "Failed to remove dir %s", full.c_str());
      return false;
    }
  }
  return true;
}

}  // namespace xfer
