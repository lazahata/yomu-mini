#include "app/BookCache.h"

#include <HalStorage.h>
#include <Logging.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "app/Settings.h"

namespace BookCache {

uint32_t key(const char* path) {
  uint32_t h = 2166136261u;
  if (!path) {
    return h;
  }
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(path); *p; ++p) {
    h ^= *p;
    h *= 16777619u;
  }
  return h;
}

void removeFor(const char* bookPath) {
  if (!bookPath || bookPath[0] == '\0') {
    return;
  }
  const uint32_t h = key(bookPath);
  char p[64];
  auto drop = [&](const char* prefix) {
    snprintf(p, sizeof(p), "%s/%s_%08lx.bin", Settings::kDir, prefix, static_cast<unsigned long>(h));
    if (Storage.exists(p)) {
      Storage.remove(p);
      LOG_INF("CACHE", "Removed %s", p);
    }
  };
  drop("a");
  drop("b");
  drop("t");
  drop("c");
  drop("p");
  drop("i");
  drop("s");
  drop("m");
  snprintf(p, sizeof(p), "%s/r_%08lx.ml", Settings::kDir, static_cast<unsigned long>(h));
  if (Storage.exists(p)) {
    Storage.remove(p);
    LOG_INF("CACHE", "Removed %s", p);
  }
  // Page indexes are per face: t_<book>_<face>.bin
  char leafPrefix[16];
  snprintf(leafPrefix, sizeof(leafPrefix), "t_%08lx_", static_cast<unsigned long>(h));
  HalFile dir = Storage.open(Settings::kDir);
  std::vector<std::string> faced;
  faced.reserve(4);
  if (dir && dir.isDirectory()) {
    char name[HalFile::kMaxNameBytes];
    for (HalFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
      if (file.isDirectory() || file.getName(name, sizeof(name)) == 0) {
        continue;
      }
      if (strncmp(name, leafPrefix, strlen(leafPrefix)) == 0) {
        faced.emplace_back(name);
      }
    }
  }
  dir = HalFile();
  for (const auto& leaf : faced) {
    snprintf(p, sizeof(p), "%s/%s", Settings::kDir, leaf.c_str());
    if (Storage.remove(p)) {
      LOG_INF("CACHE", "Removed %s", p);
    }
  }
  if (settings.lastBookPath[0] && strcmp(settings.lastBookPath, bookPath) == 0) {
    settings.lastBookPath[0] = '\0';
    settings.save();
  }
}

unsigned clearAll() {
  HalFile dir = Storage.open(Settings::kDir);
  if (!dir || !dir.isDirectory()) {
    return 0;
  }
  std::vector<std::string> doomed;
  doomed.reserve(64);
  char name[HalFile::kMaxNameBytes];
  for (HalFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
    if (file.isDirectory() || file.getName(name, sizeof(name)) == 0) {
      continue;
    }
    const char tag = name[0];
    const bool sidecar = name[1] == '_' &&
                         ((strchr("abtcpism", tag) != nullptr && strstr(name, ".bin") != nullptr) ||
                          (tag == 'r' && strstr(name, ".ml") != nullptr));
    const bool work = strcmp(name, "work.xhtml") == 0 || strcmp(name, "work.opf") == 0 ||
                      strcmp(name, "work.toc") == 0 || strcmp(name, "work.img") == 0 || strcmp(name, "work.idx") == 0;
    if (sidecar || work) {
      doomed.emplace_back(name);
    }
  }
  dir = HalFile();
  unsigned n = 0;
  char full[96];
  for (const auto& leaf : doomed) {
    snprintf(full, sizeof(full), "%s/%s", Settings::kDir, leaf.c_str());
    if (Storage.remove(full)) {
      ++n;
      LOG_INF("CACHE", "Cleared %s", full);
    }
  }
  LOG_INF("CACHE", "Cleared %u files", n);
  return n;
}

}  // namespace BookCache
