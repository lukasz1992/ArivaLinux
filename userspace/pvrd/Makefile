# pvrd: the DVB recorder daemon (/sbin/pvrd, started by hand or by initd) and pvr, its host-test client (not installed:
# on the box use alisocket, userspace/alisocket).
# Built by scripts/20-userspace.sh: make CC=... OUT=... install.  Host tests: sock_test.sh (TESTFLAGS: -DPVRD_TEST etc.).
CC ?= cc
OUT ?= .
TESTFLAGS ?=
LTO ?= -flto=auto -ffunction-sections	# link-time optimisation and per-function sections (make LTO= turns it off)
comma := ,
CFLAGS_OPT = -Os -fno-asynchronous-unwind-tables $(LTO)
LDFLAGS ?= -s $(if $(LTO),$(LTO) -Wl$(comma)--gc-sections)
LDLIBS ?= -lpthread
SRC = pvrd.c ctl.c rec.c ts.c fmt.c
HDR = pvrd.h proto.h ctl.h rec.h ts.h fmt.h
all: pvrd pvr
pvrd: $(SRC) $(HDR)
	$(CC) -Wall -Wextra $(TESTFLAGS) $(CFLAGS_OPT) -o $@ $(SRC) $(LDFLAGS) $(LDLIBS)
pvr: pvr.c proto.h
	$(CC) -Wall -Wextra $(TESTFLAGS) -Os -o $@ pvr.c
install: all
	cp pvrd $(OUT)/pvrd
clean:
	rm -f pvrd pvr
.PHONY: all install clean
