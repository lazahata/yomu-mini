#include "HtmlSax.h"

#include <cstring>

namespace ts {

char HtmlSax::lower(const char c) {
  if (c >= 'A' && c <= 'Z') {
    return static_cast<char>(c - 'A' + 'a');
  }
  return c;
}

bool HtmlSax::isWs(const int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

void HtmlSax::bind(const char* d, const size_t n) {
  data = d;
  len = n;
  i = 0;
  pull = nullptr;
  pullCtx = nullptr;
  winLen = 0;
  winI = 0;
  kind = Kind::Eof;
  name[0] = 0;
  ntext = 0;
  nattrs = 0;
  pos = 0;
}

void HtmlSax::bindPull(ReadFn read, void* ctx) {
  data = nullptr;
  len = 0;
  i = 0;
  pull = read;
  pullCtx = ctx;
  winLen = 0;
  winI = 0;
  kind = Kind::Eof;
  name[0] = 0;
  ntext = 0;
  nattrs = 0;
  pos = 0;
}

bool HtmlSax::ensure(const size_t n) {
  if (data) {
    return i + n <= len || i < len;
  }
  if (!pull) {
    return false;
  }
  while (winLen - winI < n) {
    if (winI > 0 && winI < winLen) {
      memmove(win, win + winI, winLen - winI);
      winLen -= winI;
      winI = 0;
    } else if (winI >= winLen) {
      winI = 0;
      winLen = 0;
    }
    if (winLen >= sizeof(win)) {
      break;
    }
    const int g = pull(pullCtx, win + winLen, static_cast<int>(sizeof(win) - winLen));
    if (g <= 0) {
      break;
    }
    winLen += static_cast<size_t>(g);
  }
  return winI < winLen;
}

int HtmlSax::peekAt(const size_t off) {
  if (!ensure(off + 1)) {
    return -1;
  }
  if (data) {
    if (i + off >= len) {
      return -1;
    }
    return static_cast<unsigned char>(data[i + off]);
  }
  if (winI + off >= winLen) {
    return -1;
  }
  return static_cast<unsigned char>(win[winI + off]);
}

int HtmlSax::peek() { return peekAt(0); }

int HtmlSax::take() {
  const int c = peek();
  if (c < 0) {
    return -1;
  }
  if (data) {
    ++i;
  } else {
    ++winI;
  }
  ++pos;
  return c;
}

void HtmlSax::skipWs() {
  while (isWs(peek())) {
    take();
  }
}

bool HtmlSax::parseComment() {
  // Caller already consumed "<!--". Track a 2-dash sliding window so any
  // odd dash run ending in "-->" (e.g. "<!-- note --->") terminates cleanly.
  int dashes = 0;
  for (;;) {
    const int c = take();
    if (c < 0) {
      return true;
    }
    if (c == '-') {
      if (dashes < 2) {
        ++dashes;
      }
    } else if (c == '>' && dashes >= 2) {
      return true;
    } else {
      dashes = 0;
    }
  }
}

bool HtmlSax::parseTag() {
  const uint32_t start = pos;
  if (take() != '<') {
    return false;
  }
  int c = peek();
  if (c == '!') {
    take();
    if (peek() == '-') {
      take();
      if (peek() == '-') {
        take();
        parseComment();
        return false;
      }
    }
    while ((c = peek()) >= 0 && c != '>') {
      take();
    }
    if (peek() == '>') {
      take();
    }
    return false;
  }
  if (c == '?') {
    take();
    while ((c = peek()) >= 0 && c != '>') {
      take();
    }
    if (peek() == '>') {
      take();
    }
    return false;
  }
  bool end = false;
  if (c == '/') {
    end = true;
    take();
  }
  skipWs();
  size_t nameN = 0;
  char raw[24];
  while ((c = peek()) >= 0 && c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '>' && c != '/') {
    if (nameN + 1 < sizeof(raw)) {
      raw[nameN++] = static_cast<char>(take());
    } else {
      take();
    }
  }
  raw[nameN] = 0;
  const char* ns = raw;
  for (size_t k = 0; k < nameN; ++k) {
    if (raw[k] == ':') {
      ns = raw + k + 1;
      nameN -= k + 1;
      break;
    }
  }
  size_t nn = nameN < sizeof(name) - 1 ? nameN : sizeof(name) - 1;
  for (size_t k = 0; k < nn; ++k) {
    name[k] = lower(ns[k]);
  }
  name[nn] = 0;
  nattrs = 0;
  bool empty = false;
  while ((c = peek()) >= 0 && c != '>') {
    skipWs();
    c = peek();
    if (c < 0 || c == '>') {
      break;
    }
    if (c == '/') {
      take();
      if (peek() == '>') {
        take();
        empty = true;
        kind = Kind::Empty;
        pos = start;
        return true;
      }
      continue;
    }
    char key[24];
    size_t keyN = 0;
    while ((c = peek()) >= 0 && c != '=' && !isWs(c) && c != '>' && c != '/') {
      if (keyN + 1 < sizeof(key)) {
        key[keyN++] = lower(static_cast<char>(take()));
      } else {
        take();
      }
    }
    key[keyN] = 0;
    const char* ks = key;
    size_t kn = keyN;
    for (size_t k = 0; k < keyN; ++k) {
      if (key[k] == ':') {
        ks = key + k + 1;
        kn = keyN - k - 1;
        break;
      }
    }
    skipWs();
    char val[256];
    size_t valN = 0;
    if (peek() == '=') {
      take();
      skipWs();
      const int q = peek();
      if (q == '"' || q == '\'') {
        take();
        while ((c = peek()) >= 0 && c != q) {
          if (valN + 1 < sizeof(val)) {
            val[valN++] = static_cast<char>(take());
          } else {
            take();
          }
        }
        if (peek() == q) {
          take();
        }
      } else {
        while ((c = peek()) >= 0 && !isWs(c) && c != '>') {
          if (c == '/' && peekAt(1) == '>') {
            break;
          }
          if (valN + 1 < sizeof(val)) {
            val[valN++] = static_cast<char>(take());
          } else {
            take();
          }
        }
      }
    }
    val[valN] = 0;
    if (nattrs + kn + valN + 3 < sizeof(attrs)) {
      attrs[nattrs++] = static_cast<char>(kn);
      memcpy(attrs + nattrs, ks, kn);
      nattrs = static_cast<uint16_t>(nattrs + kn);
      attrs[nattrs++] = static_cast<char>(valN > 255 ? 255 : valN);
      const size_t copyN = valN > 255 ? 255 : valN;
      memcpy(attrs + nattrs, val, copyN);
      nattrs = static_cast<uint16_t>(nattrs + copyN);
    }
  }
  if (peek() == '>') {
    take();
  }
  kind = end ? Kind::End : (empty ? Kind::Empty : Kind::Start);
  pos = start;
  return true;
}

bool HtmlSax::parseText() {
  const uint32_t start = pos;
  ntext = 0;
  auto utf8Need = [](int c) -> int {
    if (c < 0) {
      return 0;
    }
    if ((c & 0x80) == 0) {
      return 1;
    }
    if ((c & 0xE0) == 0xC0) {
      return 2;
    }
    if ((c & 0xF0) == 0xE0) {
      return 3;
    }
    if ((c & 0xF8) == 0xF0) {
      return 4;
    }
    return 1;
  };
  while (peek() >= 0 && peek() != '<') {
    int c = peek();
    if (c == '&') {
      if (ntext + 4 >= sizeof(text)) {
        break;
      }
      auto emitCp = [&](const uint32_t cp) {
        if (cp == 0 || (cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) {
          return;
        }
        if (cp < 0x80u) {
          text[ntext++] = static_cast<char>(cp);
        } else if (cp < 0x800u) {
          text[ntext++] = static_cast<char>(0xC0u | (cp >> 6));
          text[ntext++] = static_cast<char>(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
          text[ntext++] = static_cast<char>(0xE0u | (cp >> 12));
          text[ntext++] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
          text[ntext++] = static_cast<char>(0x80u | (cp & 0x3Fu));
        } else {
          text[ntext++] = static_cast<char>(0xF0u | (cp >> 18));
          text[ntext++] = static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
          text[ntext++] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
          text[ntext++] = static_cast<char>(0x80u | (cp & 0x3Fu));
        }
      };
      // Peek ahead for a complete &...; entity before consuming anything past '&'.
      char ent[12];
      size_t en = 0;
      bool semi = false;
      for (size_t k = 0; k + 1 < sizeof(ent); ++k) {
        const int ch = peekAt(1 + k);
        if (ch < 0 || ch == '<' || ch == '&' || isWs(ch)) {
          break;
        }
        if (ch == ';') {
          semi = true;
          break;
        }
        ent[en++] = static_cast<char>(ch);
      }
      ent[en] = 0;
      bool handled = false;
      if (semi && en > 0) {
        uint32_t cp = 0;
        bool valid = true;
        if (strcmp(ent, "amp") == 0) {
          cp = '&';
        } else if (strcmp(ent, "lt") == 0) {
          cp = '<';
        } else if (strcmp(ent, "gt") == 0) {
          cp = '>';
        } else if (strcmp(ent, "quot") == 0) {
          cp = '"';
        } else if (strcmp(ent, "apos") == 0) {
          cp = '\'';
        } else if (strcmp(ent, "nbsp") == 0) {
          cp = 0x00A0u;
        } else if (strcmp(ent, "mdash") == 0) {
          cp = 0x2014u;
        } else if (strcmp(ent, "ndash") == 0) {
          cp = 0x2013u;
        } else if (strcmp(ent, "hellip") == 0) {
          cp = 0x2026u;
        } else if (strcmp(ent, "ldquo") == 0) {
          cp = 0x201Cu;
        } else if (strcmp(ent, "rdquo") == 0) {
          cp = 0x201Du;
        } else if (strcmp(ent, "lsquo") == 0) {
          cp = 0x2018u;
        } else if (strcmp(ent, "rsquo") == 0) {
          cp = 0x2019u;
        } else if (strcmp(ent, "middot") == 0) {
          cp = 0x00B7u;
        } else if (strcmp(ent, "times") == 0) {
          cp = 0x00D7u;
        } else if (strcmp(ent, "copy") == 0) {
          cp = 0x00A9u;
        } else if (strcmp(ent, "reg") == 0) {
          cp = 0x00AEu;
        } else if (ent[0] == '#') {
          size_t ei = 1;
          const bool hex = ent[1] == 'x' || ent[1] == 'X';
          if (hex) {
            ei = 2;
          }
          bool any = false;
          while (ent[ei]) {
            const char d = ent[ei++];
            if (hex) {
              const int v = (d >= '0' && d <= '9')   ? d - '0'
                            : (d >= 'a' && d <= 'f') ? d - 'a' + 10
                            : (d >= 'A' && d <= 'F') ? d - 'A' + 10
                                                     : -1;
              if (v < 0) {
                valid = false;
                break;
              }
              any = true;
              if (cp <= 0x10FFFFu) {
                cp = (cp << 4) | static_cast<uint32_t>(v);
              }
            } else if (d >= '0' && d <= '9') {
              any = true;
              if (cp <= 0x10FFFFu) {
                cp = cp * 10u + static_cast<uint32_t>(d - '0');
              }
            } else {
              valid = false;
              break;
            }
          }
          if (!any) {
            valid = false;
          }
        } else {
          valid = false;
        }
        if (valid) {
          for (size_t s = 0; s < en + 2; ++s) {
            take();
          }
          emitCp(cp);
          handled = true;
        }
      }
      if (!handled) {
        take();
        text[ntext++] = '&';
      }
      continue;
    }
    const int need = utf8Need(c);
    if (need < 1 || ntext + static_cast<uint16_t>(need) >= sizeof(text)) {
      break;
    }
    for (int k = 0; k < need; ++k) {
      const int b = take();
      if (b < 0) {
        break;
      }
      text[ntext++] = static_cast<char>(b);
    }
  }
  text[ntext] = 0;
  kind = Kind::Text;
  pos = start;
  return ntext > 0;
}

bool HtmlSax::next() {
  for (;;) {
    const int c = peek();
    if (c < 0) {
      kind = Kind::Eof;
      return false;
    }
    if (c == '<') {
      if (parseTag()) {
        return true;
      }
      continue;
    }
    if (parseText()) {
      return true;
    }
  }
}

bool HtmlSax::attr(const char* key, char* out, const size_t cap) const {
  if (!out || cap == 0) {
    return false;
  }
  out[0] = 0;
  size_t p = 0;
  const size_t keyN = strlen(key);
  while (p < nattrs) {
    const uint8_t kn = static_cast<uint8_t>(attrs[p++]);
    if (p + kn > nattrs) {
      break;
    }
    const bool match = kn == keyN && memcmp(attrs + p, key, kn) == 0;
    p += kn;
    if (p >= nattrs) {
      break;
    }
    const uint8_t vn = static_cast<uint8_t>(attrs[p++]);
    if (p + vn > nattrs) {
      break;
    }
    if (match) {
      size_t n = vn;
      if (n >= cap) {
        n = cap - 1;
      }
      memcpy(out, attrs + p, n);
      out[n] = 0;
      return true;
    }
    p += vn;
  }
  return false;
}

bool HtmlSax::hasClass(const char* want) const {
  char cls[256];
  if (!attr("class", cls, sizeof(cls))) {
    return false;
  }
  const size_t wn = strlen(want);
  const char* s = cls;
  while (*s) {
    while (*s == ' ') {
      ++s;
    }
    const char* e = s;
    while (*e && *e != ' ') {
      ++e;
    }
    if (static_cast<size_t>(e - s) == wn && memcmp(s, want, wn) == 0) {
      return true;
    }
    s = e;
  }
  return false;
}

bool HtmlSax::hasClassPrefix(const char* prefix) const {
  char cls[256];
  if (!attr("class", cls, sizeof(cls))) {
    return false;
  }
  const size_t pn = strlen(prefix);
  const char* s = cls;
  while (*s) {
    while (*s == ' ') {
      ++s;
    }
    const char* e = s;
    while (*e && *e != ' ') {
      ++e;
    }
    if (static_cast<size_t>(e - s) >= pn && memcmp(s, prefix, pn) == 0) {
      return true;
    }
    s = e;
  }
  return false;
}

bool HtmlSax::attrContains(const char* key, const char* needle) const {
  char v[256];
  if (!attr(key, v, sizeof(v))) {
    return false;
  }
  return strstr(v, needle) != nullptr;
}

}  // namespace ts
