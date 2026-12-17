#pragma once

// FreeType-backed TTF/OTF font rasterizer for reading faces.
// Memory-backed init() borrows the caller's bytes; initStream() pulls bytes on
// demand through a read callback. FreeType allocations route to PSRAM via
// FontAlloc.h.

#include <stddef.h>
#include <stdint.h>

#include "Font.h"

typedef struct FT_LibraryRec_* FtLibraryHandle;
typedef struct FT_FaceRec_* FtFaceHandle;

namespace freeink {
namespace font {

class FtFont {
 public:
  using GlyphId = uint32_t;

  struct LineMetrics {
    int32_t ascender26_6 = 0;
    int32_t descender26_6 = 0;
    int32_t height26_6 = 0;
  };

  using ReadFn = unsigned long (*)(void* ctx, unsigned long offset, unsigned char* buffer, unsigned long count);

  enum class InitFailure : uint8_t { None, Library, Source, Allocation, OpenFace, SetSize };
  enum class HintingMode : uint8_t { Default = 0, None, Auto, Light, Native };

  struct RenderOptions {
    HintingMode hinting = HintingMode::Default;
    bool stemDarkening = false;
    int32_t embolden26_6 = 0;
    int32_t slant16_16 = 0;
  };

  FtFont() = default;
  ~FtFont();
  FtFont(const FtFont&) = delete;
  FtFont& operator=(const FtFont&) = delete;

  bool init(const uint8_t* data, uint32_t len, uint16_t sizePx, int weight = 400, bool italic = false,
            int faceIndex = 0);
  bool initStream(ReadFn read, void* ctx, unsigned long fileSize, uint16_t sizePx, int weight = 400,
                  bool italic = false, int faceIndex = 0);
  void deinit();

  InitFailure lastInitFailure() const { return lastInitFailure_; }
  int lastInitError() const { return lastInitError_; }
  int lastGlyphError() const { return lastGlyphError_; }

  bool setRenderOptions(const RenderOptions& options);

  GlyphId glyphId(uint32_t codepoint) const;
  bool lineMetrics26_6(uint32_t pixelSize26_6, LineMetrics& out);
  int16_t advance(uint32_t codepoint, uint16_t sizePx);
  const GlyphBitmap* rasterizeGlyph26_6(GlyphId glyph, uint32_t pixelSize26_6);

 private:
  void applyVariation(int weight, bool italic);
  bool ensureSize26_6(uint32_t pixelSize26_6);
  bool prepareLoad();
  bool loadGlyph(GlyphId glyph, uint32_t pixelSize26_6);
  void applyGlobalProperties() const;
  bool finishInit(uint16_t sizePx, int weight, bool italic);

  FtFaceHandle face_ = nullptr;
  void* stream_ = nullptr;     // FT_StreamRec* for the streamed path (owned)
  void* streamCtx_ = nullptr;  // StreamCtx* for the streamed path (owned)
  bool ready_ = false;
  bool obliqueShear_ = false;
  bool emboldenBold_ = false;
  uint32_t size26_6_ = 0;
  RenderOptions options_{};
  int lastGlyphError_ = 0;
  InitFailure lastInitFailure_ = InitFailure::None;
  int lastInitError_ = 0;
  GlyphBitmap glyph_{};
};

}  // namespace font
}  // namespace freeink
