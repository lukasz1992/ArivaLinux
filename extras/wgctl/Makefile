# wgctl: WireGuard control without wg, wg-quick and ip (static PIE, musl, IPv4 only), like userspace/networkd.
#   SDK (scripts/20-userspace.sh style):  make CC=<SDK_CC> OUT=<dir> BEARSSL=<BearSSL build dir> install
#   host build (tests):                   make CC=cc BEARSSL=<BearSSL built with cc> wgctl
#   host tests:                           test/host-test.sh   (needs wg on the host for the key cross-check)
# BEARSSL: a directory with inc/ and libbearssl.a (the SDK builds it in $BUILD_DIR/bearssl-$BEARSSL_VER).
CC ?= cc
OUT ?= .
BEARSSL ?= $(error set BEARSSL=<BearSSL build dir: inc/ and libbearssl.a>)
SRC = main.c genl.c netdev.c conf.c nl.c
HDR = wgctl.h
all: wgctl
wgctl: $(SRC) $(HDR)
	$(CC) -Wall -Wextra -I$(BEARSSL)/inc -o $@ $(SRC) $(BEARSSL)/libbearssl.a
install: wgctl
	cp wgctl $(OUT)/wgctl
clean:
	rm -f wgctl
.PHONY: all install clean
