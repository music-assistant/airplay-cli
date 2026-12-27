# cliairplay - Unified AirPlay streaming binary
# Supports both RAOP (AirPlay 1) and AirPlay 2 protocols

ifeq ($(CC),cc)
CC=$(lastword $(subst /, ,$(shell readlink -f `which cc` 2>/dev/null || which cc)))
endif

ifeq ($(findstring gcc,$(CC)),gcc)
CFLAGS  += -Wno-stringop-truncation -Wno-stringop-overflow -Wno-format-truncation -Wno-multichar
LDFLAGS += -lstdc++ -latomic
# Sanitizer reports need the symbols, so only strip regular builds.
ifeq ($(SANITIZE),)
LDFLAGS += -s
endif
else
CFLAGS += -fno-temp-file
LDFLAGS += -lc++
endif

PLATFORM ?= $(firstword $(subst -, ,$(CC)))
HOST ?= $(word 2, $(subst -, ,$(CC)))

# Default host detection for native builds
ifeq ($(HOST),)
UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)
ifeq ($(UNAME_S),Darwin)
HOST = macos
ifeq ($(UNAME_M),arm64)
PLATFORM = arm64
else
PLATFORM = x86_64
endif
else
HOST = linux
PLATFORM = $(UNAME_M)
endif
endif

# Directories
SRC         = src
LIBRAOP     = libraop
BUILDDIR    = build/$(HOST)/$(PLATFORM)
BINDIR      = bin

# Output binary
EXECUTABLE  = $(BINDIR)/cliairplay-$(HOST)-$(PLATFORM)
IO_TEST       = build/tests/test_ap2_io
TIMELINE_TEST = build/tests/test_ap2_timeline
EVENT_TEST    = build/tests/test_ap2_event
CLIENT_TEST   = build/tests/test_ap2_client
SESSION_TEST  = build/tests/test_ap2_session
PTP_TEST      = build/tests/test_ap2_ptp
PEERS_TEST    = build/tests/test_ap2_ptp_peers
HOST_CLOCK_TEST = build/tests/test_host_clock
OFFSET_TEST   = build/tests/test_ap2_ptp_offset
NQPTP_TEST    = build/tests/test_ap2_nqptp
TEST_CFLAGS   = -Wall -Wextra -Werror -O2 $(CPPFLAGS) $(EXTRA_CFLAGS)

# Compiler flags
DEFINES  = -DNDEBUG -D_GNU_SOURCE -DOPENSSL_SUPPRESS_DEPRECATED
CFLAGS  += -Wall -fPIC -ggdb -O2 $(DEFINES) -fdata-sections -ffunction-sections
# The C++ sources (ours and libraop's) use C++11 features (lambdas, auto, range-for);
# pin the standard since some compilers still default to an older one. Use the GNU
# dialect (g++'s default) so GNU extensions in libraop's sources keep working.
CXXFLAGS += -std=gnu++17
LDFLAGS += -lpthread -ldl -lm -L.

# Version string reported by --check/--help (src/cliairplay.c). CI overrides this
# with the exact tag (e.g. VERSION=0.3.3) when building a tagged release; local/dev
# builds fall back to `git describe`. Strip a leading "v" either way since
# cliairplay.c already prints its own "v" prefix. If git or tags aren't available
# (shallow clone, no .git) this resolves to empty and the compiled-in literal in
# cliairplay.c is used instead.
VERSION ?= $(shell git describe --tags --always --dirty 2>/dev/null)
VERSION := $(patsubst v%,%,$(VERSION))
ifneq ($(VERSION),)
DEFINES += -DCLIAIRPLAY_VERSION='"$(VERSION)"'
endif

# POSIX shared memory (shm_open/shm_unlink) for the --ptp-daemon shared clock:
# glibc exposes these via librt; macOS has them in libSystem, so link -lrt on
# Linux only.
ifeq ($(HOST),linux)
LDFLAGS += -lrt
endif

# Extra flags for cross-compilation, e.g. building macOS x86_64 on an arm64 host:
#   make HOST=macos PLATFORM=x86_64 EXTRA_CFLAGS="-arch x86_64" EXTRA_LDFLAGS="-arch x86_64"
CFLAGS  += $(EXTRA_CFLAGS)
LDFLAGS += $(EXTRA_LDFLAGS)

# Sanitizer build for the tests (Linux only); run `make clean` first when
# switching from a regular build, e.g.:
#   make test STATIC=1 SANITIZE=address,undefined
ifneq ($(SANITIZE),)
SANITIZE_FLAGS = -fsanitize=$(SANITIZE) -fno-omit-frame-pointer -g
CFLAGS      += $(SANITIZE_FLAGS)
TEST_CFLAGS += $(SANITIZE_FLAGS)
LDFLAGS     += -fsanitize=$(SANITIZE)
endif

# Paths into libraop submodule
TOOLS       = $(LIBRAOP)/crosstools/src
DMAP_PARSER = $(LIBRAOP)/dmap-parser
MDNS        = $(LIBRAOP)/libmdns/targets
CODECS      = $(LIBRAOP)/libcodecs/targets
OPENSSL     = $(LIBRAOP)/libopenssl/targets/$(HOST)/$(PLATFORM)

vpath %.c $(TOOLS):$(LIBRAOP)/src:$(DMAP_PARSER):$(SRC)
vpath %.cpp $(TOOLS):$(LIBRAOP)/src:$(SRC)

INCLUDE = -I$(TOOLS) \
	-I$(DMAP_PARSER) \
	-I$(MDNS)/include/mdnssvc -I$(MDNS)/include/mdnssd \
	-I$(OPENSSL)/include \
	-I$(CODECS)/include/addons -I$(CODECS)/include/flac \
	-I$(CODECS)/include/shine -I$(CODECS)/include/faac \
	-I$(CODECS)/include/alac \
	-I$(LIBRAOP)/src -I$(LIBRAOP)/src/inc \
	-I$(LIBRAOP)/crosstools/src \
	-I$(SRC)

# libraop core sources (RAOP protocol)
RAOP_SOURCES = raop_client.c rtsp_client.c \
	aes.c aes_ctr.c \
	dmap_parser.c \
	alac.c

# AirPlay 2 sources (new)
AP2_SOURCES = ap2_client.c ap2_hap.c ap2_io.c ap2_nqptp.c ap2_ptp.c ap2_ptp_offset.c ap2_ptp_peers.c ap2_ptp_shm.c ap2_plist.c ap2_mrp.c ap2_session.c

# Common/CLI sources
CLI_SOURCES = cross_log.c cross_ssl.c cross_util.c cross_net.c platform.c host_clock.c \
	cliairplay.c aac_enc.c raop_session.c raop_rtsp.c artwork.c announce.c pairing.cpp bplist.cpp ap2_bplist.cpp alac_ext.cpp

# Pre-built static libraries
# We use a patched copy of libcodecs.a with the buggy alac_create_encoder removed,
# replaced by our alac_ext.cpp which properly handles 24-bit audio.
# Keep the copy next to the original: on some platforms libcodecs.a is a "thin"
# archive that references its member libraries by path relative to its own
# directory, so copying it elsewhere would break those references at link time.
LIBCODECS_PATCHED = $(CODECS)/$(HOST)/$(PLATFORM)/libcodecs_patched.a
LIBRARY = $(LIBCODECS_PATCHED) $(MDNS)/$(HOST)/$(PLATFORM)/libmdns.a $(FFMPEG_LIBS)

# FFmpeg's native AAC encoder, the only part of FFmpeg that is built. The
# pinned commit (release 9.0.3) is fetched and built once per platform, outside
# BUILDDIR so `make clean` keeps it. Building only from C and inline assembly
# needs no assembler besides the compiler.
FFMPEG_SHA     = 76c070aa057b590b75343e848f8b98b03c496572
FFMPEG_URL     = https://github.com/FFmpeg/FFmpeg.git
FFMPEG         = build/ffmpeg/$(FFMPEG_SHA)/$(HOST)-$(PLATFORM)
FFMPEG_LIBS    = $(FFMPEG)/lib/libavcodec.a $(FFMPEG)/lib/libavutil.a
FFMPEG_CONFIG  = --cc="$(CC)" --cross-prefix="$(filter-out $(CC),$(CC:%gcc=%))" \
	--enable-cross-compile --target-os=$(HOST:macos=darwin) --arch=$(PLATFORM) \
	--extra-cflags="$(EXTRA_CFLAGS)" --extra-ldflags="$(EXTRA_LDFLAGS)" \
	--enable-pic --disable-x86asm --disable-debug --disable-doc --disable-programs \
	--disable-autodetect --disable-network --disable-everything --enable-encoder=aac \
	--disable-avformat --disable-avfilter --disable-avdevice --disable-swscale \
	--disable-swresample

ifeq ($(STATIC),)
LDFLAGS += -lcrypto
else
LIBRARY += $(OPENSSL)/libopenssl.a
DEFINES += -DSSL_STATIC_LIB
endif

# Object files
OBJECTS_RAOP = $(patsubst %.c,$(BUILDDIR)/%.o,$(RAOP_SOURCES))
OBJECTS_AP2  = $(patsubst %.c,$(BUILDDIR)/%.o,$(AP2_SOURCES))
OBJECTS_CLI  = $(patsubst %.c,$(BUILDDIR)/%.o,$(filter %.c,$(CLI_SOURCES)))
OBJECTS_CLI += $(patsubst %.cpp,$(BUILDDIR)/%.o,$(filter %.cpp,$(CLI_SOURCES)))

OBJECTS_ALL = $(OBJECTS_RAOP) $(OBJECTS_AP2) $(OBJECTS_CLI)
CLIENT_TEST_OBJECTS = $(filter-out $(BUILDDIR)/ap2_client.o \
	$(BUILDDIR)/cliairplay.o $(BUILDDIR)/cross_ssl.o,$(OBJECTS_ALL))

TEST_EXECUTABLE = $(BUILDDIR)/test-mrp-artwork
TEST_OBJECTS = $(BUILDDIR)/test_mrp_artwork.o \
	$(BUILDDIR)/ap2_mrp.o $(BUILDDIR)/ap2_io.o $(BUILDDIR)/ap2_plist.o \
	$(BUILDDIR)/ap2_bplist.o $(BUILDDIR)/bplist.o \
	$(BUILDDIR)/artwork.o $(BUILDDIR)/cross_log.o
RAOP_LIFECYCLE_TEST_EXECUTABLE = $(BUILDDIR)/test-ap2-raop-lifecycle
RAOP_LIFECYCLE_TEST_OBJECTS = $(BUILDDIR)/test_ap2_raop_lifecycle.o \
	$(BUILDDIR)/ap2_client_raop_lifecycle_test.o \
	$(BUILDDIR)/raop_session_raop_lifecycle_test.o \
	build/tests/cross_ssl.o \
	$(filter-out $(BUILDDIR)/ap2_client.o $(BUILDDIR)/cliairplay.o \
		$(BUILDDIR)/raop_session.o $(BUILDDIR)/cross_ssl.o,$(OBJECTS_ALL))
RAOP_LIFECYCLE_TEST_DEFINES = \
	-Draopcl_create=ap2_test_raopcl_create \
	-Draopcl_connect=ap2_test_raopcl_connect \
	-Draopcl_disconnect=ap2_test_raopcl_disconnect \
	-Draopcl_destroy=ap2_test_raopcl_destroy \
	-Draopcl_state=ap2_test_raopcl_state \
	-Draopcl_stop=ap2_test_raopcl_stop \
	-Draopcl_flush=ap2_test_raopcl_flush \
	-Draopcl_start_at=ap2_test_raopcl_start_at \
	-Draopcl_set_volume=ap2_test_raopcl_set_volume \
	-Draopcl_get_ntp=ap2_test_raopcl_get_ntp \
	-Draopcl_latency=ap2_test_raopcl_latency \
	-Draopcl_sample_rate=ap2_test_raopcl_sample_rate \
	-Draopcl_is_connected=ap2_test_raopcl_is_connected \
	-Draopcl_is_sane=ap2_test_raopcl_is_sane
RAOP_SESSION_TEST = build/tests/test_raop_session
ANNOUNCE_TEST = build/tests/test_announce
AAC_TEST      = build/tests/test_aac_enc

all: directory $(EXECUTABLE)

# libraop's raopcl_get_ntp reads crosstools' gettime_us. Rename crosstools'
# definition so the one in host_clock.c serves libraop instead (crosstools'
# own gettime_ms keeps the renamed wall clock version).
$(BUILDDIR)/cross_util.o: CPPFLAGS += -Dgettime_us=crosstools_gettime_us

# libraop keeps a raopcl's RTSP client private, yet STOP has to send TEARDOWN
# before raopcl_disconnect joins the RTP threads, and the audio loop has to see
# the receiver close the connection. Route raop_client.c's rtspcl_create through
# raop_rtsp.c, which records the client for its owner (tests/test_ap2_client.c
# pins that raopcl_create still creates it there).
$(BUILDDIR)/raop_client.o: CPPFLAGS += -Drtspcl_create=raop_rtsp_create

# Our fixes to libraop's sources live in patches/, one file per source: the
# build compiles a patched copy and the submodule stays at its pinned commit.
# A patch that no longer applies fails the build.
PATCHED_SOURCES = $(patsubst patches/libraop-%.patch,%,$(wildcard patches/libraop-*.patch))

$(BUILDDIR)/%.c: %.c patches/libraop-%.patch
	@mkdir -p $(dir $@)
	patch -s -F0 -o $@.tmp $^
	mv $@.tmp $@

$(PATCHED_SOURCES:%=$(BUILDDIR)/%.o): $(BUILDDIR)/%.o: $(BUILDDIR)/%.c
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) $< -c -o $@

# The submake gets none of this make's command-line variables: they would
# override FFmpeg's own.
$(FFMPEG)/lib/libavcodec.a:
	rm -rf $(FFMPEG).tmp $(FFMPEG)
	mkdir -p $(FFMPEG).tmp/src
	cd $(FFMPEG).tmp/src && git init -q && \
		git fetch -q --depth 1 $(FFMPEG_URL) $(FFMPEG_SHA) && git checkout -q FETCH_HEAD && \
		./configure --prefix="$(CURDIR)/$(FFMPEG).tmp/out" $(FFMPEG_CONFIG) && \
		MAKEFLAGS= $(MAKE) -j$$(getconf _NPROCESSORS_ONLN) install-headers install-libs
	mv $(FFMPEG).tmp/out $(FFMPEG)
	rm -rf $(FFMPEG).tmp

$(FFMPEG)/lib/libavutil.a: $(FFMPEG)/lib/libavcodec.a

$(BUILDDIR)/aac_enc.o: CPPFLAGS += -I$(FFMPEG)/include
$(BUILDDIR)/aac_enc.o: $(FFMPEG)/lib/libavcodec.a

directory:
	@mkdir -p $(BUILDDIR)
	@mkdir -p $(BINDIR)

# Create patched libcodecs without the buggy alac_create_encoder
$(LIBCODECS_PATCHED): $(CODECS)/$(HOST)/$(PLATFORM)/libcodecs.a
	cp $< $@
	ar d $@ alac_wrapper.o 2>/dev/null || true

$(EXECUTABLE): $(OBJECTS_ALL) $(LIBCODECS_PATCHED) $(FFMPEG_LIBS)
	$(CXX) $(OBJECTS_ALL) $(LIBRARY) $(LDFLAGS) -o $@

$(TEST_EXECUTABLE): $(TEST_OBJECTS) $(OPENSSL)/libopenssl.a
	$(CXX) $(TEST_OBJECTS) $(OPENSSL)/libopenssl.a $(LDFLAGS) -o $@

$(RAOP_LIFECYCLE_TEST_EXECUTABLE): $(RAOP_LIFECYCLE_TEST_OBJECTS) $(LIBCODECS_PATCHED) $(OPENSSL)/libopenssl.a
	$(CXX) $(RAOP_LIFECYCLE_TEST_OBJECTS) \
		$(filter-out $(OPENSSL)/libopenssl.a,$(LIBRARY)) $(OPENSSL)/libopenssl.a \
		$(LDFLAGS) -o $@

$(BUILDDIR)/test_mrp_artwork.o: tests/test_mrp_artwork.c
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) $< -c -o $@

$(BUILDDIR)/test_ap2_raop_lifecycle.o: tests/test_ap2_raop_lifecycle.c
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) $< -c -o $@

$(BUILDDIR)/ap2_client_raop_lifecycle_test.o: $(SRC)/ap2_client.c Makefile
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) $(RAOP_LIFECYCLE_TEST_DEFINES) $< -c -o $@

$(BUILDDIR)/raop_session_raop_lifecycle_test.o: $(SRC)/raop_session.c Makefile
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) $(RAOP_LIFECYCLE_TEST_DEFINES) $< -c -o $@

$(BUILDDIR)/%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) $< -c -o $@

$(BUILDDIR)/%.o: %.cpp
	$(CXX) $(CXXFLAGS) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) $< -c -o $@

clean:
	rm -rf $(BUILDDIR) $(EXECUTABLE) $(LIBCODECS_PATCHED) build/tests

# The CLI checks in `test` expect the binary to fail and swallow its exit
# status, so they rely on this to fail on a sanitizer report (and show it).
no_sanitizer_report = case "$(1)" in *Sanitizer*|*"runtime error:"*) \
	printf '%s\n' "$(1)" >&2; false;; esac

test: directory $(EXECUTABLE) $(TIMELINE_TEST) $(EVENT_TEST) $(IO_TEST) $(CLIENT_TEST) \
		$(SESSION_TEST) $(PTP_TEST) $(PEERS_TEST) $(HOST_CLOCK_TEST) $(OFFSET_TEST) $(NQPTP_TEST) \
		$(TEST_EXECUTABLE) \
		$(RAOP_LIFECYCLE_TEST_EXECUTABLE) $(RAOP_SESSION_TEST) $(ANNOUNCE_TEST) $(AAC_TEST)
	$(TIMELINE_TEST)
	$(EVENT_TEST)
	$(IO_TEST)
	$(CLIENT_TEST)
	python3 tests/check_session_setup.py $(CLIENT_TEST)
	python3 tests/check_connect_status.py $(EXECUTABLE)
	$(SESSION_TEST)
	$(PTP_TEST)
	$(PEERS_TEST)
	$(HOST_CLOCK_TEST)
	$(OFFSET_TEST)
	$(NQPTP_TEST)
	$(TEST_EXECUTABLE)
	$(RAOP_LIFECYCLE_TEST_EXECUTABLE)
	$(RAOP_SESSION_TEST)
	$(ANNOUNCE_TEST)
	$(AAC_TEST)
	python3 tests/mrp_artwork_matrix.py --help >/dev/null
	@missing_pipe="$$($(EXECUTABLE) --protocol raop \
		127.0.0.1 2>&1 || true)"; \
		$(call no_sanitizer_report,$$missing_pipe) && \
		printf '%s\n' "$$missing_pipe" | grep -q "Streaming requires --cmdpipe"
	@argv_audio="$$($(EXECUTABLE) --protocol raop --cmdpipe \
		/tmp/cliairplay-test-unused 127.0.0.1 - 2>&1 || true)"; \
		$(call no_sanitizer_report,$$argv_audio) && \
		printf '%s\n' "$$argv_audio" | \
		grep -q "Streaming audio must be provided on stdin, not argv"
# Both greps are chained with && on purpose: a recipe line reports only its
# last command's status, so separating them with ; would leave the coded-line
# assertion unenforced.
	@auth_required="$$($(EXECUTABLE) --protocol raop --pw true \
		127.0.0.1 2>&1 || true)"; \
		$(call no_sanitizer_report,$$auth_required) && \
		printf '%s\n' "$$auth_required" | \
		grep -q '^\[STATUS\] error code=auth_required http=0 detail="[^"]*"$$' && \
		printf '%s\n' "$$auth_required" | \
		grep -q "Password required but not supplied"
# A connect-path setup failure must carry its code too: without one the caller
# has nothing to fail fast on and waits out its connect timeout instead.
	@setup_failed="$$($(EXECUTABLE) --protocol raop --cmdpipe \
		/nonexistent-cliairplay-test-dir/pipe 127.0.0.1 2>&1 || true)"; \
		$(call no_sanitizer_report,$$setup_failed) && \
		printf '%s\n' "$$setup_failed" | \
		grep -q '^\[STATUS\] error code=connect_failed http=0 detail="[^"]*"$$' && \
		printf '%s\n' "$$setup_failed" | \
		grep -q "Failed to create command pipe"
# A native AirPlay 2 connect that never reaches the device (a closed port here)
# must say why.
	@pipe_dir="$$(mktemp -d)"; \
		ap2_refused="$$($(EXECUTABLE) --protocol airplay2 --port 1 --cmdpipe \
		"$$pipe_dir/pipe" 127.0.0.1 < /dev/null 2>&1 || true)"; \
		rm -rf "$$pipe_dir"; \
		$(call no_sanitizer_report,$$ap2_refused) && \
		printf '%s\n' "$$ap2_refused" | \
		grep -q "Cannot connect to 127.0.0.1:1: Connection refused"
# An Apple TV advertising a public key may still accept unpaired RAOP, so no
# secret is demanded up front: the connect attempt (to a closed port) must run.
	@pipe_dir="$$(mktemp -d)"; \
		appletv_pk="$$($(EXECUTABLE) --protocol raop --port 1 --cmdpipe \
		"$$pipe_dir/pipe" --am AppleTV2,1 \
		--pk 0000000000000000000000000000000000000000000000000000000000000000 \
		127.0.0.1 < /dev/null 2>&1 || true)"; \
		rm -rf "$$pipe_dir"; \
		$(call no_sanitizer_report,$$appletv_pk) && \
		printf '%s\n' "$$appletv_pk" | grep -q 'detail="RAOP connect failed"'
# --client-app-id takes a bundle ID and refuses anything else up front.
	@app_id_ok="$$($(EXECUTABLE) --protocol raop --client-app-id \
		io.music-assistant.mobile-client 127.0.0.1 2>&1 || true)"; \
		app_id_bad="$$($(EXECUTABLE) --protocol raop --client-app-id \
		com.example.my_app 127.0.0.1 2>&1 || true)"; \
		$(call no_sanitizer_report,$$app_id_ok) && \
		$(call no_sanitizer_report,$$app_id_bad) && \
		printf '%s\n' "$$app_id_ok" | grep -q "Streaming requires --cmdpipe" && \
		printf '%s\n' "$$app_id_bad" | grep -q -- "--client-app-id takes"
# --group-uuid takes a UUID and refuses anything else up front.
	@group_ok="$$($(EXECUTABLE) --protocol airplay2 --group-uuid \
		0a1b2c3d-0000-4000-8000-0011223344ff 127.0.0.1 2>&1 || true)"; \
		group_bad="$$($(EXECUTABLE) --protocol airplay2 --group-uuid \
		kitchen 127.0.0.1 2>&1 || true)"; \
		$(call no_sanitizer_report,$$group_ok) && \
		$(call no_sanitizer_report,$$group_bad) && \
		printf '%s\n' "$$group_ok" | grep -q "Streaming requires --cmdpipe" && \
		printf '%s\n' "$$group_bad" | grep -q -- "--group-uuid takes"

$(RAOP_SESSION_TEST): tests/test_raop_session.c src/raop_session.c \
		src/raop_session.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) $(INCLUDE) tests/test_raop_session.c \
		src/raop_session.c $(EXTRA_LDFLAGS) -o $@

$(ANNOUNCE_TEST): tests/test_announce.c src/announce.c src/announce.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -Isrc tests/test_announce.c src/announce.c \
		$(EXTRA_LDFLAGS) -lm -o $@

$(AAC_TEST): tests/test_aac_enc.c src/aac_enc.c src/aac_enc.h $(FFMPEG_LIBS) Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -Isrc -I$(FFMPEG)/include tests/test_aac_enc.c src/aac_enc.c \
		$(FFMPEG_LIBS) $(EXTRA_LDFLAGS) -lpthread -lm -o $@

$(SESSION_TEST): tests/test_ap2_session.c src/ap2_session.c src/ap2_session.h \
		src/ap2_io.c src/ap2_io.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) $(INCLUDE) -Dpoll=ap2_session_test_poll \
		-c src/ap2_session.c -o build/tests/ap2_session_fifo_test.o
	$(CC) $(TEST_CFLAGS) $(INCLUDE) tests/test_ap2_session.c \
		build/tests/ap2_session_fifo_test.o src/ap2_io.c $(TOOLS)/cross_log.c \
		$(EXTRA_LDFLAGS) -lpthread -o $@

# ap2_ptp.c binds ephemeral ports and records datagrams instead of sending them.
# The daemon under test publishes and listens on its own shm object and control
# ports, so a real daemon (or nqptp) on the machine is neither touched nor reached.
PTP_TEST_DEFINES = -DAP2_PTP_SHM_NAME='"/cliairplay-ptp-test"' -DAP2_PTP_CTRL_PORT=9011 \
	-DAP2_NQPTP_CTRL_PORT=9012
$(PTP_TEST): tests/test_ap2_ptp.c src/ap2_ptp.c src/ap2_ptp.h src/ap2_ptp_offset.c \
		src/ap2_ptp_offset.h src/ap2_ptp_peers.c src/ap2_ptp_peers.h src/ap2_ptp_shm.c \
		src/ap2_ptp_shm.h src/ap2_nqptp.c src/ap2_nqptp.h src/host_clock.c src/host_clock.h \
		Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) $(PTP_TEST_DEFINES) -Dbind=ap2_ptp_test_bind \
		-Dsendto=ap2_ptp_test_sendto -c src/ap2_ptp.c -o build/tests/ap2_ptp_test.o
	$(CC) $(TEST_CFLAGS) $(INCLUDE) $(PTP_TEST_DEFINES) tests/test_ap2_ptp.c \
		build/tests/ap2_ptp_test.o src/ap2_ptp_offset.c src/ap2_ptp_peers.c src/ap2_ptp_shm.c \
		src/ap2_nqptp.c src/host_clock.c $(TOOLS)/cross_log.c $(LDFLAGS) -o $@

$(NQPTP_TEST): tests/test_ap2_nqptp.c src/ap2_nqptp.c src/ap2_nqptp.h src/host_clock.c \
		src/host_clock.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) $(INCLUDE) -DAP2_NQPTP_CTRL_PORT=9013 tests/test_ap2_nqptp.c \
		src/ap2_nqptp.c src/host_clock.c $(TOOLS)/cross_log.c $(LDFLAGS) -o $@

$(OFFSET_TEST): tests/test_ap2_ptp_offset.c src/ap2_ptp_offset.c src/ap2_ptp_offset.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -Isrc tests/test_ap2_ptp_offset.c src/ap2_ptp_offset.c \
		$(EXTRA_LDFLAGS) -o $@

$(PEERS_TEST): tests/test_ap2_ptp_peers.c src/ap2_ptp_peers.c src/ap2_ptp_peers.h \
		src/ap2_ptp_shm.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -Isrc tests/test_ap2_ptp_peers.c src/ap2_ptp_peers.c \
		$(EXTRA_LDFLAGS) -o $@

$(HOST_CLOCK_TEST): tests/test_host_clock.c src/host_clock.c src/host_clock.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -Isrc tests/test_host_clock.c src/host_clock.c \
		$(EXTRA_LDFLAGS) -o $@

$(TIMELINE_TEST): tests/test_ap2_timeline.c src/ap2_timeline.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -Isrc $< $(EXTRA_LDFLAGS) -o $@

$(EVENT_TEST): tests/test_ap2_event.c build/tests/ap2_mrp.o \
		$(BUILDDIR)/ap2_io.o $(BUILDDIR)/ap2_plist.o \
		$(BUILDDIR)/ap2_bplist.o $(BUILDDIR)/bplist.o \
		$(BUILDDIR)/cross_log.o Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) $(INCLUDE) \
		$< build/tests/ap2_mrp.o $(BUILDDIR)/ap2_io.o \
		$(BUILDDIR)/ap2_plist.o $(BUILDDIR)/ap2_bplist.o \
		$(BUILDDIR)/bplist.o $(BUILDDIR)/cross_log.o \
		$(OPENSSL)/libopenssl.a $(LDFLAGS) -o $@

$(IO_TEST): tests/test_ap2_io.c src/ap2_io.c src/ap2_io.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) -Isrc tests/test_ap2_io.c src/ap2_io.c \
		$(EXTRA_LDFLAGS) -lpthread -o $@

# The client under test reaches these PTP calls through tests/test_ap2_client.c,
# which records when a session stops its PTP traffic.
CLIENT_TEST_DEFINES = -Dap2_ptp_shared_active=ap2cl_test_ptp_shared_active \
	-Dap2_ptp_shared_unregister=ap2cl_test_ptp_shared_unregister \
	-Dap2_ptp_set_peers=ap2cl_test_ptp_set_peers
build/tests/ap2_client.o: src/ap2_client.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) -DAP2_TESTING $(CLIENT_TEST_DEFINES) $< -c -o $@

build/tests/ap2_mrp.o: src/ap2_mrp.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) -DAP2_TESTING $< -c -o $@

build/tests/cross_ssl.o: $(TOOLS)/cross_ssl.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(INCLUDE) -DSSL_STATIC_LIB $< -c -o $@

build/tests/test_ap2_client_main.o: tests/test_ap2_client.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(TEST_CFLAGS) $(INCLUDE) $< -c -o $@

$(CLIENT_TEST): build/tests/test_ap2_client_main.o build/tests/ap2_client.o \
		build/tests/cross_ssl.o \
		$(CLIENT_TEST_OBJECTS) $(LIBCODECS_PATCHED) Makefile
	@mkdir -p $(dir $@)
	$(CXX) build/tests/test_ap2_client_main.o build/tests/ap2_client.o \
		build/tests/cross_ssl.o \
		$(CLIENT_TEST_OBJECTS) $(LIBCODECS_PATCHED) \
		$(MDNS)/$(HOST)/$(PLATFORM)/libmdns.a $(FFMPEG_LIBS) \
		$(OPENSSL)/libopenssl.a $(LDFLAGS) -o $@

.PHONY: all directory clean test
