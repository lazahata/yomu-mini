Import("env")

# CCFLAGS are emitted before CPPPATH. Epub.cpp and Mobi.cpp include "ts_picture.h"
# and Zip.cpp includes <puff.h> from lib/ingest/src.
env.Append(CCFLAGS=["-I" + env.subst("$PROJECT_DIR") + "/lib/ingest/src"])
