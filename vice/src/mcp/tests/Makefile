CC ?= cc
TOP_SRCDIR ?= ../../..
TOP_BUILDDIR ?= ../../../build-headless
LIBMCP ?= $(TOP_BUILDDIR)/src/mcp/libmcp.a

LIBMICROHTTPD_CFLAGS ?= $(shell pkg-config --cflags libmicrohttpd 2>/dev/null)
LIBMICROHTTPD_LIBS ?= $(shell pkg-config --libs libmicrohttpd 2>/dev/null)

CPPFLAGS += -DHAVE_CONFIG_H \
	-I$(TOP_BUILDDIR)/src \
	-I.. \
	-I../.. \
	-I$(TOP_SRCDIR)/src/lib/cjson \
	-I$(TOP_SRCDIR)/src/arch/headless \
	-I$(TOP_SRCDIR)/src/arch/gtk3 \
	-I$(TOP_SRCDIR)/src/arch/shared \
	-I$(TOP_SRCDIR)/src/arch/shared/sounddrv \
	$(LIBMICROHTTPD_CFLAGS)
CFLAGS ?= -Wall -Wextra -Werror=implicit-function-declaration
LDLIBS += $(LIBMICROHTTPD_LIBS) -pthread

OBJS = test_mcp_tools.o vice_stubs.o

.PHONY: all test clean

all: test_mcp_tools test_screenshot_recording test_ffmpegexedrv test_zmbv_avi test_soundmovie test_recording_stop_thread

$(LIBMCP):
	@if [ -f "$(TOP_BUILDDIR)/src/mcp/Makefile" ]; then \
		$(MAKE) -C "$(TOP_BUILDDIR)/src/mcp"; \
	else \
		echo "Missing $(LIBMCP). Run configure with --enable-mcp-server first."; \
		exit 1; \
	fi

test_mcp_tools: $(OBJS) $(LIBMCP)
	$(CC) $(LDFLAGS) $(OBJS) $(LIBMCP) $(LDLIBS) -o $@

# Recording-core regressions compile screenshot.c with their own stubs.
test_screenshot_recording: test_screenshot_recording.o
	$(CC) $(LDFLAGS) test_screenshot_recording.o $(LDLIBS) -o $@

# FFmpeg executable-driver regressions compile ffmpegexedrv.c with their own
# stubs and use the real coprocess helpers.
test_ffmpegexedrv: test_ffmpegexedrv.o coproc.o
	$(CC) $(LDFLAGS) test_ffmpegexedrv.o coproc.o $(LDLIBS) -o $@

# ZMBV AVI writer regressions are standalone (standard C only).
test_zmbv_avi: test_zmbv_avi.o zmbv_avi.o
	$(CC) $(LDFLAGS) test_zmbv_avi.o zmbv_avi.o -o $@

# Soundmovie audio-buffer regressions include soundmovie.c directly.
test_soundmovie: test_soundmovie.o
	$(CC) $(LDFLAGS) test_soundmovie.o $(LDLIBS) -o $@

# Recording stop flush thread-context regression: links real sound.c,
# soundmovie.c and mainlock.c with the GTK build config (USE_VICE_THREAD) and
# assertions enabled (no NDEBUG). Unused sound.c functions are discarded by
# --gc-sections so the test needs no emulator stubs for them.
test_recording_stop_thread.o: CFLAGS += -ffunction-sections -fdata-sections -pthread
test_recording_stop_thread: test_recording_stop_thread.o
	$(CC) $(LDFLAGS) -Wl,--gc-sections test_recording_stop_thread.o $(LDLIBS) -o $@

zmbv_avi.o: ../../lib/libzmbv/zmbv_avi.c ../../lib/libzmbv/zmbv_avi.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -I../../lib/libzmbv -c $< -o $@

test_ffmpegexedrv.o: ../../gfxoutputdrv/ffmpegexedrv.c

coproc.o: ../../arch/shared/coproc.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

test: test_mcp_tools test_screenshot_recording test_ffmpegexedrv test_zmbv_avi test_soundmovie test_recording_stop_thread
	./test_mcp_tools
	./test_screenshot_recording
	./test_ffmpegexedrv
	./test_zmbv_avi
	./test_soundmovie
	./test_recording_stop_thread

clean:
	rm -f $(OBJS) test_mcp_tools test_screenshot_recording.o test_screenshot_recording \
		test_ffmpegexedrv.o coproc.o test_ffmpegexedrv \
		test_zmbv_avi.o zmbv_avi.o test_zmbv_avi \
		test_soundmovie.o test_soundmovie \
		test_recording_stop_thread.o test_recording_stop_thread
