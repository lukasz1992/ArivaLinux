# satipd: SAT>IP-style server (RTSP + HTTP + RTP/RTCP) for one local DVB-S/S2 tuner.
#   host build + tests:  make && ./test-host.sh
#   SDK (MIPS32 musl):   make CC=<toolchain>/bin/mipsel-linux-musl-gcc \
#                             CFLAGS="$SDK_CFLAGS" LDFLAGS="$SDK_LDFLAGS $SDK_LDFLAGS_FINAL" WITH_FAKE=0 \
#                             STRIP=<toolchain>/bin/mipsel-linux-musl-strip OUT=<dir> install
# (sdk.conf: SDK_CFLAGS, SDK_LDFLAGS, SDK_LDFLAGS_FINAL; the binary goes to the overlay, see README.md)
CC ?= cc
CFLAGS ?= -O2
STRIP ?= strip
OUT ?= .
WITH_FAKE ?= 1				# fake backend (host tests); the SDK build uses WITH_FAKE=0
WARN = -Wall -Wextra -std=gnu11
ifeq ($(WITH_FAKE),1)
WARN += -DWITH_FAKE
endif
SRC = main.c session.c rtsp.c http.c rtp.c stream.c tuner.c params.c blk.c util.c be_dvb.c be_fake.c
HDR = satipd.h conn.h

all: satipd

satipd: $(SRC) $(HDR)
	$(CC) $(WARN) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

install: satipd
	cp satipd $(OUT)/satipd
	$(STRIP) $(OUT)/satipd

test: satipd
	./test-host.sh

clean:
	rm -f satipd

.PHONY: all install test clean
