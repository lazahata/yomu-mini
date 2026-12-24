# Native host test build for yomu-mini (ingest + typeset + dither + TTC utils).
# Firmware builds use PlatformIO (`pio run`).

CC ?= cc
CXX ?= c++

BUILD := build/host
DEPFLAGS := -MMD -MP

COMMON_INC := \
	-Itest/port \
	-Ilib/Book \
	-Ilib/Memory \
	-Ilib/ScratchHeap \
	-Ilib/ingest/src \
	-Ilib/typeset/src \
	-Ilib/ReadFace \
	-Ilib/Utf8 \
	-Ilib/ingest/third_party/tjpgd \
	-Ilib/ingest/third_party/pngle \
	-Ilib/Miniz

CXXFLAGS ?= -std=gnu++20 -O2 -Wall -Wextra -Werror \
	-Wno-unused-parameter -Wno-unused-variable -Wno-sign-compare -Wno-unused-but-set-variable \
	-Wno-unused-function -Wno-missing-field-initializers -Wno-unknown-warning-option \
	-DTS_MAX_GLYPHS=256 -D_FILE_OFFSET_BITS=64 $(COMMON_INC) $(DEPFLAGS)

CFLAGS ?= -std=gnu11 -O2 -w -D_FILE_OFFSET_BITS=64 \
	-DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_ARCHIVE_APIS \
	-DMINIZ_NO_ARCHIVE_WRITING_APIS -DMINIZ_NO_ZLIB_COMPATIBLE_NAMES \
	-DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_ZLIB_APIS \
	$(COMMON_INC) $(DEPFLAGS)

INGEST_CPPS := \
	lib/ingest/src/AtomFile.cpp \
	lib/ingest/src/Epub.cpp \
	lib/ingest/src/FaceCss.cpp \
	lib/ingest/src/HtmlIR.cpp \
	lib/ingest/src/HtmlSax.cpp \
	lib/ingest/src/Mobi.cpp \
	lib/ingest/src/PicturePage.cpp \
	lib/ingest/src/TextIr.cpp \
	lib/ingest/src/Zip.cpp

INGEST_CS := \
	lib/ingest/src/dec_tjpgd.c \
	lib/ingest/src/dec_pngle.c \
	lib/Miniz/miniz.c

TYPESET_CPPS := \
	lib/typeset/src/Kinsoku.cpp \
	lib/typeset/src/Layout.cpp

SUPPORT_CPPS := \
	lib/Utf8/Utf8.cpp \
	test/port/HalPosix.cpp

CORE_OBJS := \
	$(patsubst %.cpp,$(BUILD)/%.o,$(INGEST_CPPS) $(TYPESET_CPPS) $(SUPPORT_CPPS)) \
	$(patsubst %.c,$(BUILD)/%.o,$(INGEST_CS))

TESTS := \
	$(BUILD)/test_typeset \
	$(BUILD)/test_layout \
	$(BUILD)/test_htmlir \
	$(BUILD)/test_ytc

.PHONY: all test clean

all: $(TESTS)

test: $(TESTS)
	$(BUILD)/test_typeset
	$(BUILD)/test_layout
	$(BUILD)/test_htmlir
	$(BUILD)/test_ytc

$(BUILD)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/test_typeset: $(BUILD)/test/test_typeset.o $(CORE_OBJS)
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BUILD)/test_layout: $(BUILD)/test/test_layout.o $(BUILD)/lib/typeset/src/Layout.o $(BUILD)/lib/typeset/src/Kinsoku.o
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BUILD)/test_htmlir: $(BUILD)/test/test_htmlir.o \
	$(BUILD)/lib/ingest/src/HtmlSax.o \
	$(BUILD)/lib/ingest/src/HtmlIR.o \
	$(BUILD)/lib/ingest/src/FaceCss.o \
	$(BUILD)/lib/Utf8/Utf8.o
	$(CXX) $(CXXFLAGS) $^ -o $@

$(BUILD)/test_ytc: $(BUILD)/test/test_ytc.o \
	$(BUILD)/lib/Book/YtcBook.o \
	$(BUILD)/lib/ScratchHeap/ScratchHeap.o \
	$(BUILD)/lib/Miniz/miniz.o \
	$(BUILD)/test/port/HalPosix.o
	$(CXX) $(CXXFLAGS) $^ -o $@

clean:
	rm -rf $(BUILD)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
