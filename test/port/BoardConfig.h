#pragma once

struct BoardConfig {
  int displayWidth;
  int displayHeight;
  static BoardConfig ACTIVE;
};

extern "C" void ts_board_set(int page_w, int page_h);
