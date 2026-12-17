#include "FtFont.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MODULE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_OUTLINE_H

#include <algorithm>
#include <climits>
#include <cstring>

#include "FontAlloc.h"

namespace freeink {
namespace font {

namespace {

void* ftAlloc(FT_Memory, long size) { return size > 0 ? fiFontMalloc(static_cast<size_t>(size)) : nullptr; }
void ftFree(FT_Memory, void* block) { fiFontFree(block); }
void* ftRealloc(FT_Memory, long currentSize, long newSize, void* block) {
  if (currentSize < 0 || newSize < 0) return nullptr;
  return fiFontRealloc(block, static_cast<size_t>(newSize));
}

FT_Library g_lib = nullptr;
FT_MemoryRec_ g_ftMemory{};

bool ensureLib(FT_Error* error = nullptr) {
  if (g_lib) {
    if (error) *error = 0;
    return true;
  }
  g_ftMemory.user = nullptr;
  g_ftMemory.alloc = &ftAlloc;
  g_ftMemory.free = &ftFree;
  g_ftMemory.realloc = &ftRealloc;
  const FT_Error initError = FT_New_Library(&g_ftMemory, &g_lib);
  if (error) *error = initError;
  if (initError != 0) return false;
  FT_Add_Default_Modules(g_lib);
  return true;
}

constexpr uint32_t kTagWght = FT_MAKE_TAG('w', 'g', 'h', 't');
constexpr uint32_t kTagItal = FT_MAKE_TAG('i', 't', 'a', 'l');
constexpr uint32_t kTagSlnt = FT_MAKE_TAG('s', 'l', 'n', 't');

#if FREEINK_FONT_ENABLE_AUTOHINT
constexpr bool kAutohintCompiled = true;
#else
constexpr bool kAutohintCompiled = false;
#endif
#if FREEINK_FONT_ENABLE_NATIVE_HINTING
constexpr bool kNativeHintingCompiled = true;
#else
constexpr bool kNativeHintingCompiled = false;
#endif

FT_Int32 loadFlagsFor(const FtFont::RenderOptions& options) {
  FT_Int32 flags = FT_LOAD_NO_BITMAP;
  flags |= (options.hinting == FtFont::HintingMode::Light) ? FT_LOAD_TARGET_LIGHT : FT_LOAD_TARGET_NORMAL;
  switch (options.hinting) {
    case FtFont::HintingMode::Auto:
      flags |= FT_LOAD_FORCE_AUTOHINT;
      break;
    case FtFont::HintingMode::None:
      flags |= FT_LOAD_NO_HINTING | FT_LOAD_NO_AUTOHINT;
      break;
    case FtFont::HintingMode::Light:
      break;
    case FtFont::HintingMode::Native:
    case FtFont::HintingMode::Default:
    default:
      flags |= FT_LOAD_NO_AUTOHINT;
      break;
  }
  return flags;
}

struct StreamCtx {
  FtFont::ReadFn read;
  void* ctx;
  bool failed;
};

unsigned long ftStreamIo(FT_Stream stream, unsigned long offset, unsigned char* buffer, unsigned long count) {
  if (count == 0) return 0;
  auto* c = static_cast<StreamCtx*>(stream->descriptor.pointer);
  const unsigned long actual = c->read(c->ctx, offset, buffer, count);
  if (actual != count) c->failed = true;
  return actual;
}

void ftStreamClose(FT_Stream) {}

int32_t fixed16_16To26_6(const long value) {
  const int64_t wide = value;
  const int64_t rounded = wide >= 0 ? (wide + 512) >> 10 : -((-wide + 512) >> 10);
  return int32_t(std::clamp<int64_t>(rounded, INT32_MIN, INT32_MAX));
}

}  // namespace

FtFont::~FtFont() { deinit(); }

void FtFont::deinit() {
  if (face_) {
    FT_Done_Face(static_cast<FT_Face>(face_));
    face_ = nullptr;
  }
  fiFontFree(stream_);
  stream_ = nullptr;
  fiFontFree(streamCtx_);
  streamCtx_ = nullptr;
  ready_ = false;
  lastGlyphError_ = 0;
  lastInitFailure_ = InitFailure::None;
  lastInitError_ = 0;
  size26_6_ = 0;
  obliqueShear_ = false;
  emboldenBold_ = false;
  options_ = RenderOptions{};
}

bool FtFont::init(const uint8_t* data, const uint32_t len, const uint16_t sizePx, const int weight, const bool italic,
                  const int faceIndex) {
  deinit();
  FT_Error libraryError = 0;
  if (!ensureLib(&libraryError)) {
    lastInitFailure_ = InitFailure::Library;
    lastInitError_ = libraryError;
    return false;
  }
  if (data == nullptr || len == 0 || faceIndex < 0) {
    lastInitFailure_ = InitFailure::Source;
    return false;
  }
  FT_Face face = nullptr;
  const FT_Error error = FT_New_Memory_Face(g_lib, data, static_cast<FT_Long>(len), faceIndex, &face);
  if (error != 0) {
    lastInitFailure_ = InitFailure::OpenFace;
    lastInitError_ = error;
    return false;
  }
  face_ = face;
  return finishInit(sizePx, weight, italic);
}

bool FtFont::initStream(const ReadFn read, void* ctx, const unsigned long fileSize, const uint16_t sizePx,
                        const int weight, const bool italic, const int faceIndex) {
  deinit();
  FT_Error libraryError = 0;
  if (!ensureLib(&libraryError)) {
    lastInitFailure_ = InitFailure::Library;
    lastInitError_ = libraryError;
    return false;
  }
  if (read == nullptr || fileSize == 0 || faceIndex < 0) {
    lastInitFailure_ = InitFailure::Source;
    return false;
  }

  auto* sc = static_cast<StreamCtx*>(fiFontMalloc(sizeof(StreamCtx)));
  auto* stream = static_cast<FT_StreamRec*>(fiFontMalloc(sizeof(FT_StreamRec)));
  if (!sc || !stream) {
    lastInitFailure_ = InitFailure::Allocation;
    fiFontFree(stream);
    fiFontFree(sc);
    return false;
  }
  *sc = StreamCtx{read, ctx, false};
  std::memset(stream, 0, sizeof(*stream));
  stream->size = fileSize;
  stream->pos = 0;
  stream->descriptor.pointer = sc;
  stream->read = &ftStreamIo;
  stream->close = &ftStreamClose;
  streamCtx_ = sc;
  stream_ = stream;

  FT_Open_Args args{};
  args.flags = FT_OPEN_STREAM;
  args.stream = stream;
  FT_Face face = nullptr;
  const FT_Error error = FT_Open_Face(g_lib, &args, faceIndex, &face);
  if (error != 0) {
    lastInitFailure_ = InitFailure::OpenFace;
    lastInitError_ = error;
    fiFontFree(stream);
    fiFontFree(sc);
    stream_ = nullptr;
    streamCtx_ = nullptr;
    return false;
  }
  face_ = face;
  return finishInit(sizePx, weight, italic);
}

bool FtFont::finishInit(const uint16_t sizePx, const int weight, const bool italic) {
  auto face = static_cast<FT_Face>(face_);
  applyVariation(weight, italic);
  size26_6_ = 0;
  if (!ensureSize26_6(uint32_t(sizePx) * 64u)) {
    lastInitFailure_ = InitFailure::SetSize;
    lastInitError_ = lastGlyphError_;
    FT_Done_Face(face);
    face_ = nullptr;
    return false;
  }
  ready_ = true;
  return true;
}

void FtFont::applyVariation(const int weight, const bool italic) {
  auto face = static_cast<FT_Face>(face_);
  obliqueShear_ = false;
  emboldenBold_ = false;
  const bool wantBold = weight >= 600;
  FT_MM_Var* mm = nullptr;
  if (FT_Get_MM_Var(face, &mm) != 0 || mm == nullptr) {
    obliqueShear_ = italic;
    emboldenBold_ = wantBold;
  } else {
    FT_Fixed coords[16];
    const FT_UInt n = mm->num_axis < 16 ? mm->num_axis : 16;
    bool haveItalAxis = false;
    bool haveWghtAxis = false;
    for (FT_UInt i = 0; i < n; ++i) {
      coords[i] = mm->axis[i].def;
      const FT_ULong tag = mm->axis[i].tag;
      if (tag == kTagWght) {
        FT_Fixed w = static_cast<FT_Fixed>(weight) * 65536;
        if (w < mm->axis[i].minimum) w = mm->axis[i].minimum;
        if (w > mm->axis[i].maximum) w = mm->axis[i].maximum;
        coords[i] = w;
        haveWghtAxis = true;
      } else if (italic && tag == kTagItal) {
        coords[i] = mm->axis[i].maximum;
        haveItalAxis = true;
      } else if (italic && tag == kTagSlnt) {
        coords[i] = mm->axis[i].minimum;
        haveItalAxis = true;
      }
    }
    FT_Set_Var_Design_Coordinates(face, n, coords);
    FT_Done_MM_Var(g_lib, mm);
    obliqueShear_ = italic && !haveItalAxis;
    emboldenBold_ = wantBold && !haveWghtAxis;
  }
}

bool FtFont::setRenderOptions(const RenderOptions& options) {
  options_ = options;
  bool supported = true;
  if ((options.hinting == HintingMode::Auto || options.hinting == HintingMode::Light) && !kAutohintCompiled) {
    supported = false;
  }
  if (options.hinting == HintingMode::Native && !kNativeHintingCompiled) {
    supported = false;
  }
  return supported;
}

void FtFont::applyGlobalProperties() const {
  if (!ensureLib()) return;
  FT_Bool noStemDarkening = options_.stemDarkening ? 0 : 1;
  FT_Property_Set(g_lib, "autofitter", "no-stem-darkening", &noStemDarkening);
  FT_Property_Set(g_lib, "cff", "no-stem-darkening", &noStemDarkening);
}

bool FtFont::ensureSize26_6(const uint32_t pixelSize26_6) {
  if (!face_ || pixelSize26_6 < 64 || pixelSize26_6 > 0xFFFFFFu) return false;
  if (pixelSize26_6 == size26_6_) return true;
  const FT_Error error = FT_Set_Char_Size(static_cast<FT_Face>(face_), pixelSize26_6, pixelSize26_6, 72, 72);
  if (error != 0) {
    lastGlyphError_ = error;
    return false;
  }
  size26_6_ = pixelSize26_6;
  return true;
}

bool FtFont::prepareLoad() {
  if (!ready_) return false;
  applyGlobalProperties();
  const int64_t syntheticItalic = obliqueShear_ ? 13763 : 0;
  const FT_Fixed shear =
      static_cast<FT_Fixed>(std::clamp<int64_t>(syntheticItalic + options_.slant16_16, INT32_MIN, INT32_MAX));
  FT_Matrix matrix{0x10000L, shear, 0, 0x10000L};
  FT_Set_Transform(static_cast<FT_Face>(face_), shear ? &matrix : nullptr, nullptr);
  return true;
}

bool FtFont::loadGlyph(const GlyphId glyph, const uint32_t pixelSize26_6) {
  lastGlyphError_ = 0;
  if (!glyph || !ensureSize26_6(pixelSize26_6) || !prepareLoad()) return false;
  auto face = static_cast<FT_Face>(face_);
  const FT_Error loadError = FT_Load_Glyph(face, glyph, loadFlagsFor(options_));
  if (loadError != 0) {
    lastGlyphError_ = loadError;
    return false;
  }
  FT_GlyphSlot slot = face->glyph;
  const int64_t syntheticBold = emboldenBold_ ? int64_t(pixelSize26_6) / 26 : 0;
  const FT_Pos strength =
      static_cast<FT_Pos>(std::clamp<int64_t>(syntheticBold + options_.embolden26_6, INT32_MIN, INT32_MAX));
  if (strength && slot->format == FT_GLYPH_FORMAT_OUTLINE) {
    const FT_Error error = FT_Outline_Embolden(&slot->outline, strength);
    if (error != 0) {
      lastGlyphError_ = error;
      return false;
    }
  }
  return true;
}

FtFont::GlyphId FtFont::glyphId(const uint32_t codepoint) const {
  return ready_ ? FT_Get_Char_Index(static_cast<FT_Face>(face_), codepoint) : 0;
}

bool FtFont::lineMetrics26_6(const uint32_t pixelSize26_6, LineMetrics& out) {
  out = LineMetrics{};
  if (!ensureSize26_6(pixelSize26_6)) return false;
  const auto& metrics = static_cast<FT_Face>(face_)->size->metrics;
  out = {int32_t(std::clamp<int64_t>(metrics.ascender, INT32_MIN, INT32_MAX)),
         int32_t(std::clamp<int64_t>(metrics.descender, INT32_MIN, INT32_MAX)),
         int32_t(std::clamp<int64_t>(metrics.height, INT32_MIN, INT32_MAX))};
  return true;
}

int16_t FtFont::advance(const uint32_t codepoint, const uint16_t sizePx) {
  if (!loadGlyph(glyphId(codepoint), uint32_t(sizePx) * 64u)) return 0;
  auto slot = static_cast<FT_Face>(face_)->glyph;
  const int32_t adv26_6 = fixed16_16To26_6(slot->linearHoriAdvance);
  return int16_t(std::clamp<int32_t>(adv26_6 >> 6, INT16_MIN, INT16_MAX));
}

const GlyphBitmap* FtFont::rasterizeGlyph26_6(const GlyphId glyph, const uint32_t pixelSize26_6) {
  if (!loadGlyph(glyph, pixelSize26_6)) return nullptr;
  FT_GlyphSlot s = static_cast<FT_Face>(face_)->glyph;
  if (s->format != FT_GLYPH_FORMAT_BITMAP) {
    const FT_Error error = FT_Render_Glyph(s, FT_RENDER_MODE_NORMAL);
    if (error != 0) {
      lastGlyphError_ = error;
      return nullptr;
    }
  }
  if (s->bitmap.width > UINT16_MAX || s->bitmap.rows > UINT16_MAX || s->bitmap_left < INT16_MIN ||
      s->bitmap_left > INT16_MAX || s->bitmap_top < INT16_MIN || s->bitmap_top > INT16_MAX ||
      (s->advance.x >> 6) < INT16_MIN || (s->advance.x >> 6) > INT16_MAX) {
    return nullptr;
  }
  glyph_.pixels = s->bitmap.buffer;  // 8-bit coverage; valid until next load
  glyph_.width = static_cast<uint16_t>(s->bitmap.width);
  glyph_.height = static_cast<uint16_t>(s->bitmap.rows);
  glyph_.xoff = static_cast<int16_t>(s->bitmap_left);
  glyph_.yoff = static_cast<int16_t>(-s->bitmap_top);
  glyph_.advance = static_cast<int16_t>(s->advance.x >> 6);
  return &glyph_;
}

}  // namespace font
}  // namespace freeink
