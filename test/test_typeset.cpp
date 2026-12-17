#include "Atom.h"
#include "AtomFile.h"
#include "Epub.h"
#include "FaceCss.h"
#include "HtmlIR.h"
#include "Kinsoku.h"
#include "Layout.h"
#include "Mobi.h"
#include "PictureDither.h"
#include "PicturePage.h"
#include "TextIr.h"
#include "TtcUtil.h"
#include "Zip.h"

#include <HalStorage.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

int g_fails = 0;

void check(const bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_fails;
  }
}

ts::Atom makeCh(const uint32_t cp) {
  ts::Atom a{};
  a.kind = ts::AtomKind::Ch;
  a.cp = cp;
  return a;
}

void testKinsoku() {
  check(ts::kinsokuCanStartColumn(0x3042), "あ starts column");
  check(!ts::kinsokuCanStartColumn(0x3002), "。 cannot start column");
  check(!ts::kinsokuCanStartColumn(0x3015), "〕 cannot start column");
  check(!ts::kinsokuCanEndColumn(0x300C), "「 cannot end column");
  check(!ts::kinsokuCanEndColumn(0x3014), "〔 cannot end column");
  check(ts::kinsokuHangs(0x3002), "。 hangs");
  check(!ts::kinsokuHangs(0x300C), "「 does not hang");
  check(ts::kinsokuHalfAdvance(0x300C), "「 is half em");
  check(ts::kinsokuBracketPairGap(0x300D, 0x300C, 20) == 10, "」「 half-em gap");
  check(ts::kinsokuBracketPairGap(0x300C, 0x300D, 20) == 0, "「」 no gap");
  check(ts::shouldRotate('A') && !ts::shouldRotate(0x4E00), "rotate ASCII not 一");
}

void testAtomFileRoundTrip() {
  const char* path = "/.yomu/test_atoms.bin";
  {
    ts::AtomWriter w;
    check(w.open(path), "AtomWriter::open");

    ts::Atom a = makeCh(0x6F22);  // 漢
    a.startEm = 120;
    a.emphasis = ts::kEmphasisBold | ts::kEmSesame;
    a.box = 3;
    a.shade = 200;
    a.rulePx = 2;
    a.ruleEm = 15;
    a.ruleRoot = 1;
    a.ruleSides = ts::kBorderTop | ts::kBorderBottom;
    a.family = ts::kFaceSans;
    check(w.write(a), "AtomWriter::write Ch");

    ts::Atom brk{};
    brk.kind = ts::AtomKind::ColumnBreak;
    brk.startEm = 2;
    brk.gapBefore = 50;
    brk.gapAfter = 25;
    check(w.write(brk), "AtomWriter::write ColumnBreak");

    ts::Atom grp{};
    grp.kind = ts::AtomKind::Group;
    grp.cp = 0x6771;
    grp.tcyCount = 2;
    grp.tcy[0] = 0x6771;
    grp.tcy[1] = 0x4EAC;
    grp.rubyCount = 2;
    grp.ruby[0] = 0x3068;
    grp.ruby[1] = 0x3046;
    grp.family = ts::kFaceSans;
    grp.box = 1;
    grp.shade = 180;
    check(w.write(grp), "AtomWriter::write Group");
    w.close();
  }

  ts::AtomReader r;
  check(r.open(path), "AtomReader::open");
  ts::Atom out{};
  check(r.next(out) && out.kind == ts::AtomKind::Ch, "read Ch");
  check(out.cp == 0x6F22 && out.startEm == 120, "Ch cp/startEm");
  check(out.emphasis == (ts::kEmphasisBold | ts::kEmSesame), "Ch emphasis");
  check(out.box == 3 && out.shade == 200, "Ch box/shade");
  check(out.rulePx == 2 && out.ruleEm == 15 && out.ruleRoot == 1, "Ch rule width");
  check(out.ruleSides == (ts::kBorderTop | ts::kBorderBottom), "Ch ruleSides");
  check(out.family == ts::kFaceSans, "Ch family sans");

  check(r.next(out) && out.kind == ts::AtomKind::ColumnBreak, "read ColumnBreak");
  check(out.startEm == 2 && out.gapBefore == 50 && out.gapAfter == 25, "ColumnBreak gaps");

  check(r.next(out) && out.kind == ts::AtomKind::Group, "read Group");
  check(out.tcyCount == 2 && out.rubyCount == 2 && out.family == ts::kFaceSans && out.box == 1 && out.shade == 180,
        "Group fields");
  check(!r.next(out), "EOF after 3 atoms");
  r.close();
  Storage.remove(path);
}

void testFaceCssAndHtmlIr() {
  char css[] =
      ".goth { font-family: sans-serif; font-weight: bold; }\n"
      ".box2 { border-top: 2px solid #000; border-bottom: 2px solid #000; background-color: #cccccc; }\n"
      ".box4 { border: 0.2em solid #000; }\n";
  ts::FaceRule rules[32]{};
  uint16_t nRules = 0;
  ts::scanFaceCss(css, std::strlen(css), rules, nRules);
  check(nRules >= 3, "FaceCss parsed >=3 rules");

  const char* html =
      "<html class=\"vrtl\"><body>"
      "<p class=\"goth\">あ</p>"
      "<p class=\"box2\">い</p>"
      "<p class=\"box4\">う</p>"
      "</body></html>";

  std::vector<ts::Atom> atoms;
  ts::AtomSink sink{};
  sink.ctx = &atoms;
  sink.emit = [](void* ctx, const ts::Atom& a, uint32_t) -> bool {
    static_cast<std::vector<ts::Atom>*>(ctx)->push_back(a);
    return true;
  };
  sink.rules = rules;
  sink.nRules = nRules;

  ts::HtmlIRResult res{};
  check(ts::htmlToAtoms(html, std::strlen(html), sink, &res), "htmlToAtoms ok");
  check(res.mode == ts::WritingMode::VerticalRl, "html mode vertical");

  const ts::Atom* aA = nullptr;
  const ts::Atom* aI = nullptr;
  const ts::Atom* aU = nullptr;
  for (const auto& a : atoms) {
    if (a.kind != ts::AtomKind::Ch) continue;
    if (a.cp == 0x3042) aA = &a;
    if (a.cp == 0x3044) aI = &a;
    if (a.cp == 0x3046) aU = &a;
  }
  check(aA && aA->family == ts::kFaceSans && (aA->emphasis & ts::kEmphasisBold) != 0, "gothic + bold atom");
  check(aI && aI->box != 0 && aI->ruleSides == (ts::kBorderTop | ts::kBorderBottom) && aI->rulePx == 2 &&
            aI->shade >= 190 && aI->shade <= 215,
        "partial 2-side border + px + shade");
  check(aU && aU->box != 0 && aU->ruleSides == 0 && aU->ruleEm == 20, "4-side border + em width");

  // Layout should propagate gothic, bold, box, rulePx, ruleEm, ruleSides, shade to GlyphRun.
  ts::LayoutOptions opt{};
  opt.width = 200;
  opt.height = 400;
  opt.em = 20;
  opt.mode = ts::WritingMode::VerticalRl;

  ts::PageLayouter lay;
  lay.begin(opt);
  for (size_t i = 0; i < atoms.size(); ++i) {
    lay.feed(atoms[i], static_cast<uint32_t>(i));
  }
  check(lay.finish(), "layout finished");
  const ts::GlyphRun* gA = nullptr;
  const ts::GlyphRun* gI = nullptr;
  const ts::GlyphRun* gU = nullptr;
  for (uint16_t i = 0; i < lay.pageGlyphCount(); ++i) {
    const ts::GlyphRun& g = lay.page()[i];
    if (g.cp == 0x3042) gA = &g;
    if (g.cp == 0x3044) gI = &g;
    if (g.cp == 0x3046) gU = &g;
  }
  check(gA && (gA->flags & ts::kRunGothic) != 0 && (gA->flags & ts::kRunBold) != 0, "GlyphRun gothic + bold");
  check(gI && gI->box != 0 && gI->ruleSides == (ts::kBorderTop | ts::kBorderBottom) && gI->rulePx == 2 &&
            gI->shade >= 190,
        "GlyphRun partial border + shade");
  check(gU && gU->box != 0 && gU->ruleSides == 0 && gU->ruleEm == 20, "GlyphRun 4-side em border");
}

void testTextIr() {
  const char* path = "/.yomu/test_aozora.txt";
  const char* sample = "漢字《かんじ》と｜東京《とうきょう》\n";
  {
    HalFile f;
    check(Storage.openFileForWrite("T", path, f), "write sample txt");
    f.write(sample, std::strlen(sample));
    f.close();
  }
  HalFile f;
  check(Storage.openFileForRead("T", path, f), "read sample txt");
  ts::Utf8AtomReader reader;
  reader.bind(&f);
  int rubyAtoms = 0;
  ts::Atom a{};
  uint32_t pos = 0;
  while (reader.next(a, pos)) {
    if (a.rubyCount > 0) {
      ++rubyAtoms;
    }
  }
  check(rubyAtoms >= 2, "TextIr parsed implicit and explicit ruby");
  f.close();
  Storage.remove(path);
}

void testPictureDither() {
  int16_t cur[4]{};
  int16_t next[4]{};
  uint8_t packed[1]{};
  const uint8_t gray[4] = {255, 160, 96, 0};
  ts::ditherRow(gray, 4, cur, next, packed, 0);
  check(packed[0] == 0x30, "1-bit Floyd-Steinberg ditherRow");
  const ts::FitBox fit = ts::containFit(100, 100, 480, 800);
  check(fit.w == 100 && fit.h == 100 && fit.x == 190 && fit.y == 350, "containFit centers small image");

  // White-margin protection: mid-gray photo pixel beside pure white (255) margin
  // must not leak error speckles into the white margin.
  {
    int16_t c[8]{};
    int16_t nx[8]{};
    uint8_t row[8] = {150, 150, 150, 150, 255, 255, 255, 255};
    uint8_t out[1]{};
    ts::ditherRow(row, 8, c, nx, out, 0);
    check((out[0] & 0x0Fu) == 0, "white margin pixels stay free of dithering speckles");
    // Next row of pure white margin must also stay spotless despite carried error.
    uint8_t whiteRow[8] = {255, 255, 255, 255, 255, 255, 255, 255};
    out[0] = 0;
    ts::ditherRow(whiteRow, 8, c, nx, out, 0);
    check(out[0] == 0, "pure white row below photo stays spotless");
  }

  // Line-art classification + 0.32 coverage cutRow (white <= 173 -> ink).
  {
    uint8_t lineArt[32];
    std::memset(lineArt, 255, sizeof(lineArt));
    lineArt[0] = 0;
    lineArt[1] = 173;  // just at 0.32 coverage cut -> ink
    lineArt[2] = 174;  // just above cut -> white
    check(ts::isLineArtImage(lineArt, sizeof(lineArt)), "mostly B/W image classified as line art");
    uint8_t cutOut[4]{};
    ts::cutRow(lineArt, 8, cutOut, 0);
    check(cutOut[0] == 0xC0u, "cutRow thresholds at 173");

    uint8_t photo[32];
    std::memset(photo, 150, sizeof(photo));
    check(!ts::isLineArtImage(photo, sizeof(photo)), "mid-gray image classified as photo");
  }

  // JPEG EXIF orientation 6 (90° CW): raw 40x20 reports oriented size 20x40.
  {
    const uint8_t jpeg[] = {
        0xFF, 0xD8,              // SOI
        0xFF, 0xE1, 0x00, 0x22,  // APP1, length 34 (2 + 32)
        'E',  'x',  'i',  'f',  0x00, 0x00,
        'M',  'M',  0x00, 0x2A,  // big-endian TIFF
        0x00, 0x00, 0x00, 0x08,  // IFD0 offset = 8
        0x00, 0x01,              // 1 entry
        0x01, 0x12,              // tag 0x0112 (Orientation)
        0x00, 0x03,              // type SHORT
        0x00, 0x00, 0x00, 0x01,  // count 1
        0x00, 0x06, 0x00, 0x00,  // value 6 (90° CW)
        0x00, 0x00, 0x00, 0x00,  // next IFD
        0xFF, 0xC0, 0x00, 0x0B,  // SOF0
        0x08,                    // 8-bit precision
        0x00, 0x14,              // height = 20
        0x00, 0x28,              // width = 40
        0x01, 0x01, 0x11, 0x00,  // 1 component
        0xFF, 0xD9,              // EOI
    };
    const char* path = "/.yomu/test_exif.jpg";
    HalFile f;
    check(Storage.openFileForWrite("T", path, f), "write exif jpeg");
    f.write(jpeg, sizeof(jpeg));
    f.close();
    check(Storage.openFileForRead("T", path, f), "read exif jpeg");
    uint16_t w = 0;
    uint16_t h = 0;
    check(ts::imagePixelSize(f, w, h) && w == 20 && h == 40, "EXIF orientation 6 swaps 40x20 -> 20x40");
    f.close();
    Storage.remove(path);
  }
}

void testPictureSidecar() {
  auto makeGrayPng = [](const uint16_t w, const uint16_t h, const uint8_t shade) {
    auto crc32 = [](const uint8_t* data, const size_t len) {
      uint32_t c = 0xFFFFFFFFu;
      for (size_t i = 0; i < len; ++i) {
        c ^= data[i];
        for (int b = 0; b < 8; ++b) {
          c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
      }
      return c ^ 0xFFFFFFFFu;
    };
    auto pushBe32 = [](std::vector<uint8_t>& out, const uint32_t v) {
      out.push_back(static_cast<uint8_t>(v >> 24));
      out.push_back(static_cast<uint8_t>(v >> 16));
      out.push_back(static_cast<uint8_t>(v >> 8));
      out.push_back(static_cast<uint8_t>(v));
    };
    auto addChunk = [&](std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& body) {
      pushBe32(out, static_cast<uint32_t>(body.size()));
      const size_t start = out.size();
      out.insert(out.end(), type, type + 4);
      out.insert(out.end(), body.begin(), body.end());
      pushBe32(out, crc32(out.data() + start, 4 + body.size()));
    };

    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    pushBe32(ihdr, w);
    pushBe32(ihdr, h);
    ihdr.push_back(8);  // bit depth
    ihdr.push_back(0);  // grayscale
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    addChunk(png, "IHDR", ihdr);

    std::vector<uint8_t> raw;
    for (uint16_t y = 0; y < h; ++y) {
      raw.push_back(0);  // filter None
      for (uint16_t x = 0; x < w; ++x) {
        raw.push_back(shade);
      }
    }
    const uint16_t rlen = static_cast<uint16_t>(raw.size());
    const uint16_t nlen = static_cast<uint16_t>(~rlen);
    std::vector<uint8_t> zlib = {0x78, 0x01, 0x01, static_cast<uint8_t>(rlen & 0xFF), static_cast<uint8_t>(rlen >> 8),
                                 static_cast<uint8_t>(nlen & 0xFF), static_cast<uint8_t>(nlen >> 8)};
    zlib.insert(zlib.end(), raw.begin(), raw.end());
    uint32_t s1 = 1;
    uint32_t s2 = 0;
    for (const uint8_t b : raw) {
      s1 = (s1 + b) % 65521u;
      s2 = (s2 + s1) % 65521u;
    }
    pushBe32(zlib, (s2 << 16) | s1);
    addChunk(png, "IDAT", zlib);
    addChunk(png, "IEND", {});
    return png;
  };

  const char* picPath = "/.yomu/test_pic4.bin";
  const char* pngA = "/.yomu/test_a.png";
  const char* pngB = "/.yomu/test_b.png";
  const auto bytesA = makeGrayPng(4, 3, 0);
  const auto bytesB = makeGrayPng(6, 5, 0);
  {
    HalFile f;
    check(Storage.openFileForWrite("T", pngA, f) && f.write(bytesA.data(), bytesA.size()) == bytesA.size(),
          "write pngA");
    f.close();
    check(Storage.openFileForWrite("T", pngB, f) && f.write(bytesB.data(), bytesB.size()) == bytesB.size(),
          "write pngB");
    f.close();
  }

  constexpr uint16_t kW = 16;
  constexpr uint16_t kH = 16;
  {
    ts::PictureWriter w;
    check(w.begin(picPath, kW, kH, false), "PIC4 begin");
    for (uint16_t i = 1; i <= 50; ++i) {
      HalFile img;
      check(Storage.openFileForRead("T", (i == 50) ? pngB : pngA, img), "open test png");
      const uint16_t id = w.addPng(img);
      img.close();
      check(id == i, "PIC4 stores beyond old 48-picture cap");
    }
    w.end();
  }
  {
    ts::PictureWriter w;
    check(w.begin(picPath, kW, kH, true) && w.count() == 50, "PIC4 append resumes at 50");
    for (uint16_t i = 51; i <= 55; ++i) {
      HalFile img;
      check(Storage.openFileForRead("T", (i == 55) ? pngB : pngA, img), "open append png");
      const uint16_t id = w.addPng(img);
      img.close();
      check(id == i, "PIC4 append assigns sequential id > 50");
    }
    w.end();
  }

  int sw = 0;
  int sh = 0;
  check(ts::pictureSize(picPath, 1, &sw, &sh) && sw == 4 && sh == 3, "PIC4 pictureSize id 1");
  check(ts::pictureSize(picPath, 50, &sw, &sh) && sw == 6 && sh == 5, "PIC4 pictureSize id 50");
  check(ts::pictureSize(picPath, 55, &sw, &sh) && sw == 6 && sh == 5, "PIC4 pictureSize id 55");
  check(!ts::pictureSize(picPath, 56, &sw, &sh), "PIC4 rejects out-of-range id");

  std::vector<uint8_t> page(ts::pictureRowBytes(kW) * kH, 0);
  check(ts::pictureRead(picPath, 55, kW, kH, page.data(), page.size()), "PIC4 pictureRead id 55");
  bool hasInk = false;
  for (const uint8_t b : page) {
    if (b != 0) {
      hasInk = true;
      break;
    }
  }
  check(hasInk, "PIC4 id 55 bitmap contains decoded ink");

  Storage.remove(picPath);
  Storage.remove(pngA);
  Storage.remove(pngB);
}

void testMarginLayout() {
  ts::LayoutOptions opt{};
  opt.width = 480;
  opt.height = 800;
  opt.em = 40;
  opt.margin = 32;
  opt.mode = ts::WritingMode::VerticalRl;

  ts::PageLayouter lay;
  lay.begin(opt);
  lay.feed(makeCh(0x3042), 0);
  check(lay.finish() && lay.pageGlyphCount() == 1, "margin layout commits glyph");
  if (lay.pageGlyphCount() == 1) {
    check(lay.page()[0].y >= 32, "margin lowers vertical column top");
  }
}

// Build a minimal valid uncompressed PalmDOC MOBI file and verify MobiBook::open & ingest.
void putBe16(std::vector<uint8_t>& v, const size_t off, const uint16_t x) {
  v[off] = static_cast<uint8_t>(x >> 8);
  v[off + 1] = static_cast<uint8_t>(x);
}
void putBe32(std::vector<uint8_t>& v, const size_t off, const uint32_t x) {
  v[off] = static_cast<uint8_t>(x >> 24);
  v[off + 1] = static_cast<uint8_t>(x >> 16);
  v[off + 2] = static_cast<uint8_t>(x >> 8);
  v[off + 3] = static_cast<uint8_t>(x);
}

void testMinimalMobi() {
  const char* html = "<html><body><p>吾輩は猫である。</p></body></html>";
  const size_t htmlLen = std::strlen(html);

  // PalmDB header (78 bytes) + 2 record info entries (16 bytes) + 2 pad bytes = 96 bytes.
  const size_t rec0Off = 96;
  const size_t rec0Size = 256;
  const size_t rec1Off = rec0Off + rec0Size;
  std::vector<uint8_t> mobi(rec1Off + htmlLen, 0);

  // PDB name + type/creator "BOOKMOBI"
  std::memcpy(mobi.data(), "TestMobi", 8);
  std::memcpy(mobi.data() + 60, "BOOKMOBI", 8);
  putBe16(mobi, 76, 2);  // numRecords = 2

  // Record 0 entry
  putBe32(mobi, 78, static_cast<uint32_t>(rec0Off));
  // Record 1 entry
  putBe32(mobi, 86, static_cast<uint32_t>(rec1Off));

  // Record 0: PalmDOC header (16 bytes)
  putBe16(mobi, rec0Off + 0, 1);  // compression = 1 (uncompressed)
  putBe32(mobi, rec0Off + 4, static_cast<uint32_t>(htmlLen));
  putBe16(mobi, rec0Off + 8, 1);     // textRecordCount = 1
  putBe16(mobi, rec0Off + 10, 4096); // recordSize = 4096

  // MOBI header at rec0 + 16
  std::memcpy(mobi.data() + rec0Off + 16, "MOBI", 4);
  putBe32(mobi, rec0Off + 20, 232);    // headerLength
  putBe32(mobi, rec0Off + 24, 2);      // mobiType = book
  putBe32(mobi, rec0Off + 28, 65001);  // textEncoding = UTF-8
  putBe32(mobi, rec0Off + 36, 6);      // fileVersion = 6
  putBe32(mobi, rec0Off + 108, 0xFFFFFFFFu);  // firstImageIndex = none
  putBe32(mobi, rec0Off + 128, 0);            // exthFlags = 0

  // Record 1: HTML bytes
  std::memcpy(mobi.data() + rec1Off, html, htmlLen);

  const char* path = "/.yomu/test_book.mobi";
  const char* atomPath = "/.yomu/test_mobi_atoms.bin";
  {
    HalFile f;
    check(Storage.openFileForWrite("T", path, f), "write minimal mobi");
    f.write(mobi.data(), mobi.size());
    f.close();
  }

  ts::MobiBook book;
  check(book.open(path, atomPath), "MobiBook::open");
  check(book.spineCount() >= 1, "MobiBook has spine item");

  ts::AtomReader reader;
  check(reader.open(atomPath), "open mobi atom reader");
  int chars = 0;
  ts::Atom a{};
  while (reader.next(a)) {
    if (a.kind == ts::AtomKind::Ch) {
      ++chars;
    }
  }
  check(chars == 8, "MobiBook extracted 8 Japanese chars (吾輩は猫である。)");
  reader.close();
  book.close();
  Storage.remove(path);
  Storage.remove(atomPath);
}

void testTtcUtil() {
  // Build a synthetic 4-face TTC:
  //   face 0: TrueType ('\0\1\0\0') named "Mincho"
  //   face 1: OpenType/CFF ('OTTO') named "Hiragino" — supported
  //   face 2: unknown sfnt tag ('XXXX') — must be skipped and rejected
  //   face 3: TrueType ('\0\1\0\0') named "Gothic"
  auto makeNameTable = [](const char* ascii) {
    const uint16_t strLen = static_cast<uint16_t>(std::strlen(ascii));
    // 6-byte header + 12-byte record + ascii string
    std::vector<uint8_t> t(18 + strLen, 0);
    putBe16(t, 0, 0);       // format 0
    putBe16(t, 2, 1);       // count = 1
    putBe16(t, 4, 18);      // stringOffset = 18
    putBe16(t, 6, 1);       // platform 1 (Mac)
    putBe16(t, 8, 0);       // encoding 0 (Roman)
    putBe16(t, 10, 0);      // lang 0
    putBe16(t, 12, 4);      // nameID 4 (Full Name)
    putBe16(t, 14, strLen); // length
    putBe16(t, 16, 0);      // offset
    std::memcpy(t.data() + 18, ascii, strLen);
    return t;
  };

  const auto name0 = makeNameTable("Mincho");
  const auto name1 = makeNameTable("Hiragino");
  const auto name3 = makeNameTable("Gothic");

  // Layout:
  //   0..27: TTC header (12) + 4 offsets (16)
  //   28..55: face 0 SFNT (12 + 16 = 28)
  //   56..83: face 1 CFF SFNT (12 + 16 = 28)
  //   84..111: face 2 unknown SFNT (12 + 16 = 28)
  //   112..139: face 3 SFNT (12 + 16 = 28)
  //   140..: name0, name1, name3
  const uint32_t sfnt0 = 28;
  const uint32_t sfnt1 = 56;
  const uint32_t sfnt2 = 84;
  const uint32_t sfnt3 = 112;
  const uint32_t name0Off = 140;
  const uint32_t name1Off = name0Off + static_cast<uint32_t>(name0.size());
  const uint32_t name3Off = name1Off + static_cast<uint32_t>(name1.size());
  std::vector<uint8_t> ttc(name3Off + name3.size(), 0);

  std::memcpy(ttc.data(), "ttcf", 4);
  putBe32(ttc, 4, 0x00010000u);
  putBe32(ttc, 8, 4);
  putBe32(ttc, 12, sfnt0);
  putBe32(ttc, 16, sfnt1);
  putBe32(ttc, 20, sfnt2);
  putBe32(ttc, 24, sfnt3);

  // Face 0 (TrueType)
  putBe32(ttc, sfnt0 + 0, 0x00010000u);
  putBe16(ttc, sfnt0 + 4, 1);
  std::memcpy(ttc.data() + sfnt0 + 12, "name", 4);
  putBe32(ttc, sfnt0 + 20, name0Off);
  putBe32(ttc, sfnt0 + 24, static_cast<uint32_t>(name0.size()));

  // Face 1 (CFF/OTTO)
  std::memcpy(ttc.data() + sfnt1, "OTTO", 4);
  putBe16(ttc, sfnt1 + 4, 1);
  std::memcpy(ttc.data() + sfnt1 + 12, "name", 4);
  putBe32(ttc, sfnt1 + 20, name1Off);
  putBe32(ttc, sfnt1 + 24, static_cast<uint32_t>(name1.size()));

  // Face 2 (unsupported tag)
  std::memcpy(ttc.data() + sfnt2, "XXXX", 4);
  putBe16(ttc, sfnt2 + 4, 1);

  // Face 3 (TrueType)
  putBe32(ttc, sfnt3 + 0, 0x00010000u);
  putBe16(ttc, sfnt3 + 4, 1);
  std::memcpy(ttc.data() + sfnt3 + 12, "name", 4);
  putBe32(ttc, sfnt3 + 20, name3Off);
  putBe32(ttc, sfnt3 + 24, static_cast<uint32_t>(name3.size()));

  std::memcpy(ttc.data() + name0Off, name0.data(), name0.size());
  std::memcpy(ttc.data() + name1Off, name1.data(), name1.size());
  std::memcpy(ttc.data() + name3Off, name3.data(), name3.size());

  const char* path = "/.yomu/test_col.ttc";
  {
    HalFile f;
    check(Storage.openFileForWrite("T", path, f), "write synthetic ttc");
    f.write(ttc.data(), ttc.size());
    f.close();
  }

  ttc::FaceEntry faces[8]{};
  const int n = ttc::inspectCollection(path, faces, 8);
  check(n == 3, "inspectCollection finds TrueType and CFF faces and skips unknown tag");
  if (n == 3) {
    check(faces[0].index == 0 && std::strcmp(faces[0].name, "Mincho") == 0, "TTC face 0 = Mincho");
    check(faces[1].index == 1 && std::strcmp(faces[1].name, "Hiragino") == 0, "TTC face 1 = Hiragino (CFF)");
    check(faces[2].index == 3 && std::strcmp(faces[2].name, "Gothic") == 0, "TTC face 3 = Gothic");
  }

  HalFile f;
  check(Storage.openFileForRead("T", path, f), "reopen synthetic ttc");
  uint32_t outSfnt = 0;
  uint32_t outNum = 0;
  check(ttc::resolveFace(f, static_cast<uint32_t>(ttc.size()), 0, outSfnt, outNum) && outSfnt == sfnt0 && outNum == 4,
        "resolveFace resolves TrueType face 0");
  check(ttc::resolveFace(f, static_cast<uint32_t>(ttc.size()), 1, outSfnt, outNum) && outSfnt == sfnt1 && outNum == 4,
        "resolveFace resolves CFF/OTTO face 1");
  check(!ttc::resolveFace(f, static_cast<uint32_t>(ttc.size()), 2, outSfnt, outNum),
        "resolveFace rejects unknown sfnt face 2");
  check(ttc::resolveFace(f, static_cast<uint32_t>(ttc.size()), 3, outSfnt, outNum) && outSfnt == sfnt3 && outNum == 4,
        "resolveFace resolves TrueType face 3");
  check(!ttc::resolveFace(f, static_cast<uint32_t>(ttc.size()), 4, outSfnt, outNum),
        "resolveFace rejects out-of-range face 4");
  f.close();
  Storage.remove(path);

  // Crafted TTC with huge numFonts must not overflow 12 + faceIndex * 4.
  {
    uint8_t badTtc[24]{};
    std::memcpy(badTtc, "ttcf", 4);
    badTtc[5] = 1;
    badTtc[8] = 0x40;
    badTtc[9] = 0x00;
    badTtc[10] = 0x00;
    badTtc[11] = 0x01;
    const char* badPath = "/.yomu/test_bad.ttc";
    HalFile bf;
    check(Storage.openFileForWrite("T", badPath, bf), "write bad ttc");
    bf.write(badTtc, sizeof(badTtc));
    bf.close();
    check(Storage.openFileForRead("T", badPath, bf), "read bad ttc");
    uint32_t badSfnt = 0;
    uint32_t badNum = 0;
    check(!ttc::resolveFace(bf, sizeof(badTtc), 0x40000000u, badSfnt, badNum),
          "resolveFace rejects huge numFonts/faceIndex");
    bf.close();
    Storage.remove(badPath);
  }
}

void testHtmlAndCssRegressions() {
  // 1. HTML void elements (<br>, <hr>, <img ...>) without /> must not desync depth or leak styles.
  {
    const char* html = "<html><body><p><b>あ<br>い</b>う</p></body></html>";
    std::vector<ts::Atom> atoms;
    ts::AtomSink sink{};
    sink.ctx = &atoms;
    sink.emit = [](void* ctx, const ts::Atom& a, uint32_t) -> bool {
      static_cast<std::vector<ts::Atom>*>(ctx)->push_back(a);
      return true;
    };
    check(ts::htmlToAtoms(html, std::strlen(html), sink), "void-tag htmlToAtoms ok");
    const ts::Atom* aI = nullptr;
    const ts::Atom* aU = nullptr;
    for (const auto& a : atoms) {
      if (a.kind == ts::AtomKind::Ch && a.cp == 0x3044) aI = &a;
      if (a.kind == ts::AtomKind::Ch && a.cp == 0x3046) aU = &a;
    }
    check(aI && (aI->emphasis & ts::kEmphasisBold) != 0, "char after <br> inside <b> stays bold");
    check(aU && (aU->emphasis & ts::kEmphasisBold) == 0, "char after </b> does not leak bold");
  }

  // 2. 200 consecutive comments (no stack recursion) + odd-dash comment (<!--->) + entities.
  {
    std::string html = "<html><body><p>";
    for (int i = 0; i < 200; ++i) {
      html += "<!-- c -->";
    }
    html += "<!-- note --->Tom & Jerry &#x20B9F; &#0; &mdash;&hellip;</p></body></html>";
    std::vector<ts::Atom> atoms;
    ts::AtomSink sink{};
    sink.ctx = &atoms;
    sink.emit = [](void* ctx, const ts::Atom& a, uint32_t) -> bool {
      static_cast<std::vector<ts::Atom>*>(ctx)->push_back(a);
      return true;
    };
    check(ts::htmlToAtoms(html.c_str(), html.size(), sink), "comments & entities htmlToAtoms ok");
    bool sawAmp = false;
    bool sawJ = false;
    bool sawExtB = false;
    bool sawNul = false;
    bool sawMdash = false;
    bool sawHellip = false;
    for (const auto& a : atoms) {
      if (a.kind != ts::AtomKind::Ch) continue;
      if (a.cp == '&') sawAmp = true;
      if (a.cp == 'J') sawJ = true;
      if (a.cp == 0x20B9Fu) sawExtB = true;
      if (a.cp == 0) sawNul = true;
      if (a.cp == 0x2014u) sawMdash = true;
      if (a.cp == 0x2026u) sawHellip = true;
    }
    check(sawAmp && sawJ, "unescaped & preserves following text (Tom & Jerry)");
    check(sawExtB, "4-byte numeric entity U+20B9F decoded");
    check(!sawNul, "&#0; does not emit NUL atom");
    check(sawMdash && sawHellip, "named entities &mdash; and &hellip; decoded");
  }

  // 3. FaceCss: unclosed '{' at EOF terminates cleanly, and -epub-border does not match border.
  {
    char css[] =
        ".vendor { -epub-border: 2px solid #000; my-border: 2px solid #000; }\n"
        ".unclosed { font-weight: bold;";
    ts::FaceRule rules[16]{};
    uint16_t nRules = 0;
    ts::scanFaceCss(css, std::strlen(css), rules, nRules);
    bool vendorMatched = false;
    int unclosedCount = 0;
    for (uint16_t i = 0; i < nRules; ++i) {
      if (std::strcmp(rules[i].cls, "vendor") == 0) vendorMatched = true;
      if (std::strcmp(rules[i].cls, "unclosed") == 0) ++unclosedCount;
    }
    check(!vendorMatched, "FaceCss ignores -epub-border / my-border");
    check(unclosedCount == 1, "FaceCss unclosed block emits once");
  }
}

void testMalformedInputs() {
  // 1. Malformed EXIF with IFD offset = 0xFFFFFFFE must not OOB-read.
  {
    const uint8_t badJpeg[] = {
        0xFF, 0xD8,
        0xFF, 0xE1, 0x00, 0x10,
        'E',  'x',  'i',  'f',  0x00, 0x00,
        'M',  'M',  0x00, 0x2A,
        0xFF, 0xFF, 0xFF, 0xFE,  // overflowing IFD0 offset
        0xFF, 0xC0, 0x00, 0x0B,
        0x08, 0x00, 0x10, 0x00, 0x20,
        0x01, 0x01, 0x11, 0x00,
        0xFF, 0xD9,
    };
    const char* path = "/.yomu/test_bad_exif.jpg";
    HalFile f;
    check(Storage.openFileForWrite("T", path, f), "write bad exif jpeg");
    f.write(badJpeg, sizeof(badJpeg));
    f.close();
    check(Storage.openFileForRead("T", path, f), "read bad exif jpeg");
    uint16_t w = 0, h = 0;
    check(ts::imagePixelSize(f, w, h) && w == 32 && h == 16, "overflowing EXIF IFD safely ignored");
    f.close();
    Storage.remove(path);
  }

  // 2. Malformed ZIP with uncompSize = 0xFFFFFFFF must be rejected cleanly (no malloc(0) overflow).
  {
    // Minimal ZIP: 1 local header (30+5) + 1 central dir entry (46+5) + EOCD (22).
    std::vector<uint8_t> z;
    auto pushU16 = [&](uint16_t v) {
      z.push_back(static_cast<uint8_t>(v & 0xFF));
      z.push_back(static_cast<uint8_t>(v >> 8));
    };
    auto pushU32 = [&](uint32_t v) {
      z.push_back(static_cast<uint8_t>(v & 0xFF));
      z.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
      z.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
      z.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    };
    const char* name = "a.txt";
    // Local file header
    pushU32(0x04034B50u);
    pushU16(20);
    pushU16(0);
    pushU16(0);  // stored
    pushU16(0);
    pushU16(0);
    pushU32(0);
    pushU32(0);
    pushU32(0xFFFFFFFFu);  // malicious uncompSize
    pushU16(5);
    pushU16(0);
    z.insert(z.end(), name, name + 5);
    const uint32_t cdOff = static_cast<uint32_t>(z.size());
    // Central directory header
    pushU32(0x02014B50u);
    pushU16(20);
    pushU16(20);
    pushU16(0);
    pushU16(0);
    pushU16(0);
    pushU16(0);
    pushU32(0);
    pushU32(0);
    pushU32(0xFFFFFFFFu);  // malicious uncompSize
    pushU16(5);
    pushU16(0);
    pushU16(0);
    pushU16(0);
    pushU16(0);
    pushU32(0);
    pushU32(0);
    z.insert(z.end(), name, name + 5);
    const uint32_t cdSize = static_cast<uint32_t>(z.size()) - cdOff;
    // EOCD
    pushU32(0x06054B50u);
    pushU16(0);
    pushU16(0);
    pushU16(1);
    pushU16(1);
    pushU32(cdSize);
    pushU32(cdOff);
    pushU16(0);

    const char* path = "/.yomu/test_bad.zip";
    HalFile f;
    check(Storage.openFileForWrite("T", path, f), "write bad zip");
    f.write(z.data(), z.size());
    f.close();
    ts::ZipArchive zip;
    check(zip.open(path), "open bad zip");
    const ts::ZipArchive::Entry* e = zip.find("a.txt");
    check(e != nullptr, "find bad zip entry");
    if (e) {
      size_t outLen = 0;
      uint8_t* p = zip.extract(*e, &outLen);
      check(p == nullptr, "ZipArchive::extract rejects uncompSize=0xFFFFFFFF");
      std::free(p);
    }
    zip.close();
    Storage.remove(path);
  }

  // 3. Unknown AtomKind in AtomFile must return false instead of bogus atom.
  {
    const char* path = "/.yomu/test_bad_atom.bin";
    const uint8_t badAtom[] = {'I', 'R', 'A', 'F', 0xFF};
    HalFile f;
    check(Storage.openFileForWrite("T", path, f), "write bad atom");
    f.write(badAtom, sizeof(badAtom));
    f.close();
    ts::AtomReader r;
    check(r.open(path), "open bad atom");
    ts::Atom a{};
    check(!r.next(a), "AtomReader::next rejects unknown AtomKind 0xFF");
    r.close();
    Storage.remove(path);
  }
}

void testTextIrAndLayoutRegressions() {
  // 1. TextIr: 8-kanji explicit ruby base + invalid UTF-8 continuation preserving ASCII + long heading ColumnBreak.
  {
    const char* path = "/.yomu/test_textir_reg.txt";
    std::string txt = "｜一二三四五六七八《るび》\n";
    txt.push_back(static_cast<char>(0xE3));  // truncated 3-byte sequence followed by ASCII 'A'
    txt.push_back('A');
    txt += "\n［＃大見出し］一二三四五六七八九十甲乙丙丁戊己庚辛壬癸一二三四五六七八九十甲乙丙丁［＃大見出し終わり］\n";
    HalFile f;
    check(Storage.openFileForWrite("T", path, f), "write textir regression txt");
    f.write(txt.data(), txt.size());
    f.close();

    check(Storage.openFileForRead("T", path, f), "read textir regression txt");
    ts::Utf8AtomReader reader;
    reader.bind(&f);
    bool sawRuby = false;
    bool sawAsciiA = false;
    bool sawHeadingOpen = false;
    bool sawHeadingClose = false;
    ts::Atom a{};
    uint32_t pos = 0;
    while (reader.next(a, pos)) {
      if (a.rubyCount > 0) sawRuby = true;
      if (a.kind == ts::AtomKind::Ch && a.cp == 'A') sawAsciiA = true;
      if (a.kind == ts::AtomKind::ColumnBreak) {
        if (a.cp == 1) {
          sawHeadingOpen = true;
        } else if (sawHeadingOpen && a.cp == 0) {
          sawHeadingClose = true;
        }
      }
    }
    check(sawRuby, "TextIr parses 8-kanji explicit ruby");
    check(sawAsciiA, "TextIr bad UTF-8 continuation does not swallow trailing ASCII 'A'");
    check(sawHeadingOpen && sawHeadingClose, "TextIr long heading preserves opening and closing ColumnBreak");
    f.close();
    Storage.remove(path);
  }

  // 2. Layout: ColumnBreak indent preserved across page break, and huge startEm clamped without int16 wrap.
  {
    ts::LayoutOptions opt{};
    opt.width = 120;
    opt.height = 120;
    opt.em = 20;
    opt.mode = ts::WritingMode::VerticalRl;

    ts::PageLayouter lay;
    lay.begin(opt);
    ts::Atom brk{};
    brk.kind = ts::AtomKind::ColumnBreak;
    brk.startEm = 2;  // 40px indent
    lay.feed(brk, 0);
    bool committed = false;
    for (uint32_t i = 0; i < 60; ++i) {
      if (lay.feed(makeCh(0x3042), i + 1)) {
        committed = true;
        break;
      }
    }
    check(committed, "indented block fills first page");
    lay.feed(makeCh(0x3044), 100);
    check(lay.finish() && lay.pageGlyphCount() > 0, "second page commits");
    if (lay.pageGlyphCount() > 0) {
      check(lay.page()[0].y >= 40, "indented block preserves indent on next page");
    }

    // Large startEm must clamp cleanly (never wrap negative in int16_t).
    lay.begin(opt);
    ts::Atom hugeBrk{};
    hugeBrk.kind = ts::AtomKind::ColumnBreak;
    hugeBrk.startEm = 250;
    lay.feed(hugeBrk, 0);
    lay.feed(makeCh(0x3042), 1);
    check(lay.finish() && lay.pageGlyphCount() == 1 && lay.page()[0].y >= 0,
          "large startEm clamps cleanly without negative int16 wrap");
  }
}

}  // namespace

int main() {
  ts_hal_set_root("/tmp/yomu-mini-host-test");
  testKinsoku();
  testAtomFileRoundTrip();
  testFaceCssAndHtmlIr();
  testTextIr();
  testPictureDither();
  testPictureSidecar();
  testMarginLayout();
  testMinimalMobi();
  testTtcUtil();
  testHtmlAndCssRegressions();
  testMalformedInputs();
  testTextIrAndLayoutRegressions();
  if (g_fails != 0) {
    std::fprintf(stderr, "FAILED (%d)\n", g_fails);
    return 1;
  }
  std::printf("PASS test_typeset\n");
  return 0;
}
