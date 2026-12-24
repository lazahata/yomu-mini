#include "ui/UiText.h"

#include <cstring>

namespace uiText {

#define UI_PTR(name, text) const char* name = text;
UI_STRINGS(UI_PTR)
#undef UI_PTR

const char* error(const char* en) {
  if (!en || en[0] == '\0') {
    return "";
  }
  static const struct {
    const char* key;
    const char* text;
  } kMap[] = {
      {"file not found", fileNotFound},
      {"no path", fileNotFound},
      {"text missing", fileNotFound},
      {"out of memory", outOfMemory},
      {"lru oom", outOfMemory},
      {"font cache", outOfMemory},
      {"font missing", fontMissing},
      {"not loaded", fontMissing},
      {"font maps", fontMissing},
      {"font parse", invalidFormat},
      {"ruby face", invalidFormat},
      {"face index", invalidFormat},
      {"font tiny", fileTooSmall},
      {"font read", couldNotReadFile},
      {"invalid firmware", invalidFirmware},
      {"write failed", writeFailed},
      {"could not open file", couldNotOpenFile},
      {"could not read file", couldNotReadFile},
      {"not an ESP32 image", invalidFormat},
      {"unsupported book", invalidFormat},
      {"invalid magic", invalidFormat},
      {"unsupported version", invalidFormat},
      {"corrupted header", invalidFormat},
      {"page out of range", invalidFormat},
      {"read error", couldNotReadFile},
      {"page larger than screen", fileTooLarge},
      {"page decompression failed", couldNotReadFile},
      {"file too small", fileTooSmall},
      {"file too large", fileTooLarge},
      {"wrong device", wrongDevice},
  };
  for (const auto& e : kMap) {
    if (strcmp(en, e.key) == 0) {
      return e.text;
    }
  }
  return unknownError;
}

}  // namespace uiText
