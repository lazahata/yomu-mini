#include "screens/FontsScreen.h"

#include <EpdFontFamily.h>
#include <Gfx.h>
#include <HalStorage.h>
#include <Logging.h>
#include <TtcUtil.h>
#include <Utf8.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "app/ReadingFont.h"
#include "app/Settings.h"
#include "ui/UiList.h"
#include "ui/UiText.h"
#include "ui/fontIds.h"

FontsScreen::FontsScreen(Gfx& gfx, MappedInput& input) : Screen("Fonts", gfx, input) {}

void FontsScreen::load() {
  constexpr size_t kMaxEntries = 64;
  entries.clear();
  entries.reserve(kMaxEntries);
  std::vector<std::string> files;
  files.reserve(32);
  HalFile dir = Storage.open(ReadingFont::kDir);
  if (dir && dir.isDirectory()) {
    char name[HalFile::kMaxNameBytes];
    for (HalFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
      if (file.isDirectory() || file.getName(name, sizeof(name)) == 0) {
        continue;
      }
      if (!ReadingFont::isFontFilename(name)) {
        continue;
      }
      files.emplace_back(name);
      if (files.size() >= 32) {
        break;
      }
    }
  }
  dir = HalFile();
  std::sort(files.begin(), files.end());
  for (const auto& file : files) {
    if (entries.size() >= kMaxEntries) {
      break;
    }
    char path[192];
    ReadingFont::makePath(path, sizeof(path), file.c_str());
    ttc::FaceEntry faces[16]{};
    const int nFaces = ttc::inspectCollection(path, faces, 16);
    if (nFaces > 1) {
      for (int f = 0; f < nFaces && entries.size() < kMaxEntries; ++f) {
        Entry e;
        e.file = file;
        e.faceIndex = faces[f].index;
        char lbl[96];
        if (faces[f].name[0]) {
          snprintf(lbl, sizeof(lbl), "%s #%u", faces[f].name, faces[f].index);
        } else {
          snprintf(lbl, sizeof(lbl), "%s #%u", file.c_str(), faces[f].index);
        }
        e.label = lbl;
        entries.push_back(std::move(e));
      }
    } else if (nFaces == 1 && entries.size() < kMaxEntries) {
      Entry e;
      e.file = file;
      e.faceIndex = faces[0].index;
      e.label = faces[0].name[0] ? std::string(faces[0].name) : file;
      entries.push_back(std::move(e));
    } else if (entries.size() < kMaxEntries) {
      Entry e;
      e.file = file;
      e.label = file;
      e.faceIndex = 0;
      entries.push_back(std::move(e));
    }
  }
  index = 0;
  for (size_t i = 0; i < entries.size(); ++i) {
    if (strcmp(entries[i].file.c_str(), settings.fontFile) == 0 && entries[i].faceIndex == settings.fontFaceIndex) {
      index = static_cast<int>(i);
      break;
    }
  }
  window = 0;
  LOG_INF("FONT", "%u faces, active='%s'#%u", static_cast<unsigned>(entries.size()), settings.fontFile,
          settings.fontFaceIndex);
}

void FontsScreen::loadCjk() {
  if (cjk.loaded()) {
    return;
  }
  if (!ReadingFont::loadUi(cjk)) {
    LOG_INF("FONT", "No UI font");
  }
}

void FontsScreen::onEnter() {
  Screen::onEnter();
  ReadingFont::migrate();
  loadCjk();
  load();
  requestUpdate();
}

void FontsScreen::onExit() {
  cjk.close();
  Screen::onExit();
}

void FontsScreen::activate() {
  if (entries.empty()) {
    return;
  }
  const Entry& e = entries[static_cast<size_t>(index)];
  if (!ReadingFont::setActive(e.file.c_str(), e.faceIndex)) {
    return;
  }
  finish();
}

void FontsScreen::loop() {
  if (input.wasReleased(MappedInput::Button::Back)) {
    finish();
    return;
  }
  const int count = static_cast<int>(entries.size());
  if (ui::applyDelta(index, input.consumeNavigationDelta(), count)) {
    requestUpdate();
  } else if (count > 0 && input.wasReleased(MappedInput::Button::Confirm)) {
    activate();
  }
}

void FontsScreen::render() {
  gfx.clear(false);
  gfx.drawCenteredText(FONT_UI_BOLD, 8, uiText::readingFont);

  const int rowH = gfx.lineHeight(FONT_UI) + 8;
  const int top = 40;
  const int rows = (gfx.height() - top - 24) / rowH;
  if (entries.empty()) {
    gfx.drawCenteredText(FONT_UI, gfx.height() / 2, uiText::noFonts);
    gfx.drawCenteredText(FONT_UI, gfx.height() / 2 + 28, uiText::uploadFontHint);
    presentUi();
    return;
  }

  ui::followWindow(window, index, rows);
  const int last = std::min(window + rows, static_cast<int>(entries.size()));
  char row[96];
  auto fillRow = [&](const int i) {
    const Entry& e = entries[static_cast<size_t>(i)];
    const bool active = strcmp(e.file.c_str(), settings.fontFile) == 0 && e.faceIndex == settings.fontFaceIndex;
    snprintf(row, sizeof(row), "%s%s", active ? "* " : "", e.label.c_str());
    row[utf8SafeTruncateBuffer(row, static_cast<int>(strlen(row)))] = '\0';
  };
  if (cjk.loaded()) {
    const EpdFontFamily* ui = gfx.font(FONT_UI);
    uint16_t ids[192];
    uint16_t n = 0;
    for (int i = window; i < last; ++i) {
      fillRow(i);
      const unsigned char* p = reinterpret_cast<const unsigned char*>(row);
      uint32_t cp = 0;
      while ((cp = utf8NextCodepoint(&p)) && n < 192) {
        if (ui && ui->hasCodepoint(cp)) {
          continue;
        }
        const uint16_t id = cjk.glyphId(cp);
        if (id != 0xFFFF) {
          ids[n++] = id;
        }
      }
    }
    cjk.prewarm(ids, n, false);
  }
  for (int i = window; i < last; ++i) {
    fillRow(i);
    ui::drawRow(gfx, top + (i - window) * rowH, rowH, row, i == index, cjk.loaded() ? &cjk : nullptr);
  }
  presentUi();
}
