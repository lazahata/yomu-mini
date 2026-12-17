#pragma once

#include "ui/Screen.h"

class MessageScreen final : public Screen {
  char text[96]{};
  bool allowHome = true;

 public:
  MessageScreen(Gfx& gfx, MappedInput& input, const char* message, bool allowHome = true);
  void loop() override;
  void render() override;
};
