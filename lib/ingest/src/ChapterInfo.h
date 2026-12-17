#pragma once

#include <cstdint>
#include <string>

namespace ts {

struct ChapterInfo {
  std::string name;
  uint32_t startPage = 0;
  uint32_t endPage = 0;
  // False until this chapter's atom offset is inside the indexed range.
  bool ready = false;
};

}  // namespace ts
