#pragma once

#include <BookFace.h>

#include <string>
#include <vector>

#include "core/Screen.h"

class FontsScreen final : public Screen {
  struct Entry {
    std::string file;
    std::string label;
    uint8_t faceIndex = 0;
  };
  std::vector<Entry> entries;
  int index = 0;
  int window = 0;
  BookFace cjk;

  void load();
  void loadCjk();
  void activate();

 public:
  FontsScreen(Gfx& gfx, MappedInput& input);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render() override;
};
