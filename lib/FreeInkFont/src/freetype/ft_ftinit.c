/* FreeInkFont build wrapper: compile the vendored FreeType amalgam with the
 * library build macro set, so PlatformIO compiles it as part of this lib while
 * FtFont.cpp stays a plain public-API consumer. */
#define FT2_BUILD_LIBRARY
/* Expose ftmodule.h to SCons/PlatformIO's static #include scanner (ftinit.c
 * includes it via the FT_CONFIG_MODULES_H macro, which SCons does not expand). */
#if 0
#include "../../third_party/freetype/include/freetype/config/ftmodule.h"
#endif
#include "../../third_party/freetype/src/base/ftinit.c"
