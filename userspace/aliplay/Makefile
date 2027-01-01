# aliplayerd (the player daemon) and aliplay (its socket client).  The old minimal ALSA tool "aliplay" is gone
# (kept in backups/alsa-aliplay-minimal).
#   make            the target build (CC from the SDK stage, else mipsel-sdk-cc), outputs ./aliplayerd and ./aliplay
#   make install    copy both to $(OUT)
#   make host       host check build: aliplayerd with test/play_stub.c instead of the playback
#   make pool-test  the video decoders on ES files + video pool check, for the box / AliSimulator (test/pool_test.c)
#   make check      host build of the audio decoders and the md5 check (test/md5_check.sh)
CROSS_CC ?= mipsel-sdk-cc		# the SDK stage passes CC=; by hand: the wrapper from out/<board>/bin on the PATH
HOST_CC ?= gcc
CC = $(CROSS_CC)
OUT ?= .
WARN = -Wall -Wextra
LTO ?= -flto=auto -ffunction-sections	# link-time optimisation (make LTO= for a build without)
OPT_DEC = -O2 $(LTO)		# the audio decoders: speed matters (per-file flags, see the rules below)
OPT_REST = -Os $(LTO)		# everything else: size
comma := ,
LDFLAGS ?= -s $(if $(LTO),$(LTO) -Wl$(comma)--gc-sections)
LDLIBS = -lpthread
PFMT = -include daemon/pfmt.h	# printf & co. of every object: integer-only (daemon/pfmt.h)
# the drivers' interface (ali-ve.h, ali-vpo.h) is the kernel's own copy
UAPI = ../../kernel/files/include/uapi/linux
INC = -I$(UAPI) -Idecoders -Idemux -Isources -Isinks/video -Isinks/audio -Icore -Idaemon

DEC = decoders/mp2.c decoders/mp2_tab.c decoders/synth32.c decoders/ac3.c decoders/ac3_tab.c decoders/aac.c decoders/aac_sbr.c decoders/aac_ps.c decoders/aac_tab.c \
      decoders/mp3.c decoders/mp3_tab.c decoders/audio_dec.c
DEMUX = demux/ts.c demux/dmx.c demux/pes.c
SRC = sources/dvr_pump.c sources/es_feed.c sources/remote.c sources/tsmux.c sources/tsrc.c sources/tsrc_ts.c sources/mp4.c sources/ps.c sources/mp3_src.c \
      sources/wav.c sources/stream.c
VIDEO = sinks/video/avc.c sinks/video/avc_dpb.c sinks/video/disp.c sinks/video/ring.c sinks/video/vmem.c sinks/video/hwdbg.c \
        sinks/video/m2vplay.c
AUDIO = sinks/audio/alsa.c
CORE = core/state.c core/aclock.c core/pace.c core/audio.c core/play.c core/info.c
PLAYER = $(DEC) $(DEMUX) $(SRC) $(VIDEO) $(AUDIO) $(CORE)

REST = $(filter-out $(DEC),$(PLAYER)) daemon/aliplayerd.c daemon/pfmt.c
OBJ_DEC = $(patsubst %.c,build/%.o,$(DEC))
OBJ_REST = $(patsubst %.c,build/%.o,$(REST))
OBJ_CLIENT = build/daemon/aliplay.o
# the daemon's own malloc and mmap (common/arena.h): without LTO, the definitions must stay as they are
OBJ_ARENA = build/arena.o build/arena_malloc.o
WRAP = -Wl,--wrap=__mmap,--wrap=__munmap,--wrap=__unmapself
DEPS = $(OBJ_DEC:.o=.d) $(OBJ_REST:.o=.d) $(OBJ_CLIENT:.o=.d)

all: aliplayerd aliplay

install: all
	cp aliplayerd $(OUT)/

# one object per source, the flags per file: decoders -O2, the rest -Os; -MMD tracks the headers
build/decoders/%.o: decoders/%.c
	@mkdir -p $(dir $@)
	$(CC) $(WARN) $(OPT_DEC) $(PFMT) $(INC) -MMD -MP -c -o $@ $<

build/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(WARN) $(OPT_REST) $(PFMT) $(INC) -MMD -MP -c -o $@ $<

$(OBJ_ARENA): build/%.o: ../common/%.c ../common/arena.h
	@mkdir -p $(dir $@)
	$(CC) $(WARN) -Os -ffunction-sections -c -o $@ $<

aliplayerd: $(OBJ_DEC) $(OBJ_REST) $(OBJ_ARENA)
	$(CC) $(LDFLAGS) $(WRAP) -o $@ $(OBJ_DEC) $(OBJ_REST) $(OBJ_ARENA) $(LDLIBS)

aliplay: $(OBJ_CLIENT) build/daemon/pfmt.o
	$(CC) $(LDFLAGS) -o $@ $(OBJ_CLIENT) build/daemon/pfmt.o

# the decoders on ES files, with a check of the video pool's free part (see the file); not in the image
POOL_TEST = test/pool_test.c sinks/video/avc.c sinks/video/avc_dpb.c sinks/video/disp.c sinks/video/vmem.c \
	    sinks/video/hwdbg.c sinks/video/m2vplay.c core/state.c core/info.c daemon/pfmt.c
pool-test:
	$(CC) $(WARN) $(OPT_REST) $(PFMT) $(INC) $(LDFLAGS) -o pool_test $(POOL_TEST) $(LDLIBS)
	$(CC) $(WARN) $(OPT_REST) $(INC) $(LDFLAGS) -o pool_stress test/pool_stress.c

host: CC = $(HOST_CC)
host: CFLAGS = -Wall -Wextra -O2 -g -DALIPLAY_SOCK=\"/tmp/aliplayerd-host.sock\"
host:
	$(HOST_CC) $(CFLAGS) $(INC) -o aliplayerd-host daemon/aliplayerd.c core/info.c test/play_stub.c $(LDLIBS)
	$(HOST_CC) $(CFLAGS) $(INC) -o aliplay-host daemon/aliplay.c

check:
	test/md5_check.sh /tmp/aliplay_md5

clean:
	rm -rf build aliplayerd aliplay aliplayerd-host aliplay-host pool_test pool_stress

-include $(DEPS)

.PHONY: all install pool-test host check clean
