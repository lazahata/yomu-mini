#pragma once

#include <HalStorage.h>

#include <cstdint>
#include <cstring>

namespace ttc {

constexpr int kMaxSfntTables = 64;
constexpr uint16_t kMaxVirtualHeader = 12 + kMaxSfntTables * 16;

struct FaceEntry {
  uint8_t index = 0;
  char name[48]{};
};

inline uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }

inline uint32_t be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

inline void putBe32(uint8_t* p, const uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

inline bool readExact(HalFile& file, const uint32_t off, uint8_t* dst, const uint32_t n) {
  uint32_t got = 0;
  while (got < n) {
    if (!file.seekSet(off + got)) {
      return false;
    }
    const int r = file.read(dst + got, n - got);
    if (r <= 0) {
      return false;
    }
    got += static_cast<uint32_t>(r);
  }
  return true;
}

inline bool isTtcHeader(const uint8_t hdr[12]) {
  return hdr[0] == 't' && hdr[1] == 't' && hdr[2] == 'c' && hdr[3] == 'f';
}

inline bool isCffSfnt(const uint8_t sh[4]) {
  return sh[0] == 'O' && sh[1] == 'T' && sh[2] == 'T' && sh[3] == 'O';
}

// Resolve `faceIndex` to its SFNT offset. Single-face files return sfntOut=0, numFontsOut=1.
inline bool resolveFace(HalFile& file, const uint32_t fileSize, const int faceIndex, uint32_t& sfntOut,
                        uint32_t& numFontsOut) {
  sfntOut = 0;
  numFontsOut = 1;
  if (faceIndex < 0 || fileSize < 12) {
    return false;
  }
  uint8_t hdr[12]{};
  if (!readExact(file, 0, hdr, sizeof(hdr))) {
    return false;
  }
  if (!isTtcHeader(hdr)) {
    return faceIndex == 0;
  }
  const uint32_t n = be32(hdr + 8);
  constexpr uint32_t kMaxTtcFonts = (0xFFFFFFFFu - 12u) / 4u;
  if (n == 0 || n > kMaxTtcFonts || static_cast<uint32_t>(faceIndex) >= n) {
    return false;
  }
  const uint32_t entOff = 12u + static_cast<uint32_t>(faceIndex) * 4u;
  if (entOff > fileSize || fileSize - entOff < 4) {
    return false;
  }
  uint8_t ent[4]{};
  if (!readExact(file, entOff, ent, sizeof(ent))) {
    return false;
  }
  const uint32_t sfnt = be32(ent);
  if (sfnt > fileSize || fileSize - sfnt < 12) {
    return false;
  }
  sfntOut = sfnt;
  numFontsOut = n;
  return true;
}

// Build a standalone SFNT header+table-directory for a non-zero face in a TTC.
// Every table record's offset is shifted by +outLen so virtual stream [0..outLen)
// is this header and [outLen..outLen+fileSize) is the original file verbatim.
inline bool buildVirtualHeader(HalFile& file, const uint32_t fileSize, const int faceIndex, uint8_t* outBuf,
                               const uint16_t outCap, uint16_t& outLen) {
  outLen = 0;
  if (faceIndex <= 0 || !outBuf) {
    return false;
  }
  uint32_t sfnt = 0;
  uint32_t numFonts = 0;
  if (!resolveFace(file, fileSize, faceIndex, sfnt, numFonts) || numFonts <= 1) {
    return false;
  }
  uint8_t sh[12]{};
  if (!readExact(file, sfnt, sh, sizeof(sh)) || isCffSfnt(sh)) {
    return false;
  }
  uint16_t nTables = be16(sh + 4);
  if (nTables == 0 || nTables > kMaxSfntTables) {
    return false;
  }
  const uint16_t dirLen = static_cast<uint16_t>(12u + static_cast<uint32_t>(nTables) * 16u);
  if (dirLen > outCap || dirLen > fileSize - sfnt) {
    return false;
  }
  if (!readExact(file, sfnt, outBuf, dirLen)) {
    return false;
  }
  for (uint16_t i = 0; i < nTables; ++i) {
    uint8_t* rec = outBuf + 12u + static_cast<uint32_t>(i) * 16u;
    const uint32_t off = be32(rec + 8);
    const uint32_t len = be32(rec + 12);
    if (off > fileSize || len > fileSize - off || off > 0xFFFFFFFFu - dirLen) {
      return false;
    }
    putBe32(rec + 8, off + dirLen);
  }
  outLen = dirLen;
  return true;
}

inline void appendUtf8(char* out, const size_t cap, size_t& pos, const uint32_t cp) {
  if (cp < 0x20 || cp == 0x7F) {
    return;
  }
  if (cp < 0x80) {
    if (pos + 1 < cap) {
      out[pos++] = static_cast<char>(cp);
    }
  } else if (cp < 0x800) {
    if (pos + 2 < cap) {
      out[pos++] = static_cast<char>(0xC0u | (cp >> 6));
      out[pos++] = static_cast<char>(0x80u | (cp & 0x3Fu));
    }
  } else if (cp <= 0xFFFF) {
    if (pos + 3 < cap) {
      out[pos++] = static_cast<char>(0xE0u | (cp >> 12));
      out[pos++] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
      out[pos++] = static_cast<char>(0x80u | (cp & 0x3Fu));
    }
  }
}

inline bool readNameRecord(HalFile& file, const uint32_t nameOff, const uint32_t nameLen, const uint32_t fileSize,
                           char* out, const size_t outCap) {
  if (outCap == 0) {
    return false;
  }
  out[0] = '\0';
  if (nameLen < 6 || nameOff > fileSize || nameLen > fileSize - nameOff) {
    return false;
  }
  uint8_t hdr[6]{};
  if (!readExact(file, nameOff, hdr, sizeof(hdr))) {
    return false;
  }
  uint16_t count = be16(hdr + 2);
  const uint16_t strOff = be16(hdr + 4);
  if (count > 128) {
    count = 128;
  }
  // Pick best record: prefer nameID 4 (Full Name), fallback nameID 1 (Family).
  // Prefer UTF-16BE (platform 3 or 0), fallback Mac Roman (platform 1).
  int bestScore = -1;
  uint16_t bestOff = 0;
  uint16_t bestLen = 0;
  bool bestUtf16 = false;
  for (uint16_t i = 0; i < count; ++i) {
    const uint32_t recPos = nameOff + 6u + static_cast<uint32_t>(i) * 12u;
    if (recPos + 12u > nameOff + nameLen) {
      break;
    }
    uint8_t rec[12]{};
    if (!readExact(file, recPos, rec, sizeof(rec))) {
      break;
    }
    const uint16_t plat = be16(rec + 0);
    const uint16_t enc = be16(rec + 2);
    const uint16_t lang = be16(rec + 4);
    const uint16_t nameId = be16(rec + 6);
    const uint16_t len = be16(rec + 8);
    const uint16_t off = be16(rec + 10);
    if ((nameId != 4 && nameId != 1) || len == 0 || static_cast<uint32_t>(strOff) + off + len > nameLen) {
      continue;
    }
    const bool utf16 = (plat == 3 && (enc == 1 || enc == 10)) || plat == 0;
    const bool macRoman = (plat == 1 && enc == 0);
    if (!utf16 && !macRoman) {
      continue;
    }
    int score = (nameId == 4 ? 100 : 50) + (utf16 ? 20 : 0);
    if (plat == 3 && lang == 0x0411) {
      score += 10;  // Japanese
    } else if (plat == 3 && lang == 0x0409) {
      score += 5;   // English
    }
    if (score > bestScore) {
      bestScore = score;
      bestOff = off;
      bestLen = len;
      bestUtf16 = utf16;
    }
  }
  if (bestScore < 0) {
    return false;
  }
  uint8_t raw[96]{};
  uint16_t take = bestLen;
  if (take > sizeof(raw)) {
    take = static_cast<uint16_t>(sizeof(raw));
  }
  if (bestUtf16 && (take & 1u) != 0) {
    --take;
  }
  if (take == 0 || !readExact(file, nameOff + strOff + bestOff, raw, take)) {
    return false;
  }
  size_t pos = 0;
  if (bestUtf16) {
    for (uint16_t i = 0; i + 1 < take; i += 2) {
      appendUtf8(out, outCap, pos, be16(raw + i));
    }
  } else {
    for (uint16_t i = 0; i < take; ++i) {
      if (raw[i] < 0x80) {
        appendUtf8(out, outCap, pos, raw[i]);
      }
    }
  }
  out[pos] = '\0';
  return pos > 0;
}

// Inspect a TTC file and return up to `cap` valid TrueType faces (skipping CFF/OTTO).
// Returns 0 if the file is not a TTC or unreadable.
inline int inspectCollection(const char* path, FaceEntry* out, const int cap) {
  if (!path || !out || cap <= 0) {
    return 0;
  }
  HalFile file;
  if (!Storage.openFileForRead("FONT", path, file)) {
    return 0;
  }
  const uint32_t fileSize = static_cast<uint32_t>(file.fileSize());
  if (fileSize < 16) {
    return 0;
  }
  uint8_t hdr[12]{};
  if (!readExact(file, 0, hdr, sizeof(hdr)) || !isTtcHeader(hdr)) {
    return 0;
  }
  uint32_t nFonts = be32(hdr + 8);
  if (nFonts == 0) {
    return 0;
  }
  if (nFonts > 16) {
    nFonts = 16;
  }
  int found = 0;
  for (uint32_t i = 0; i < nFonts && found < cap; ++i) {
    uint32_t sfnt = 0;
    uint32_t total = 0;
    if (!resolveFace(file, fileSize, static_cast<int>(i), sfnt, total)) {
      continue;
    }
    uint8_t sh[12]{};
    if (!readExact(file, sfnt, sh, sizeof(sh)) || isCffSfnt(sh)) {
      continue;
    }
    uint16_t nTables = be16(sh + 4);
    if (nTables == 0 || nTables > kMaxSfntTables ||
        12u + static_cast<uint32_t>(nTables) * 16u > fileSize - sfnt) {
      continue;
    }
    FaceEntry& e = out[found++];
    e.index = static_cast<uint8_t>(i);
    e.name[0] = '\0';
    for (uint16_t t = 0; t < nTables; ++t) {
      uint8_t rec[16]{};
      if (!readExact(file, sfnt + 12u + static_cast<uint32_t>(t) * 16u, rec, sizeof(rec))) {
        break;
      }
      if (rec[0] == 'n' && rec[1] == 'a' && rec[2] == 'm' && rec[3] == 'e') {
        readNameRecord(file, be32(rec + 8), be32(rec + 12), fileSize, e.name, sizeof(e.name));
        break;
      }
    }
  }
  return found;
}

}  // namespace ttc
