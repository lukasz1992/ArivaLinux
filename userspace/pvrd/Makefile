# pvrd: the DVB recorder daemon (/sbin/pvrd, started by hand or by initd).  Its client is
# /run/pvrd.sock; the application is its client (proto.h).
# Built by scripts/20-userspace.sh: make CC=... OUT=... install.  Host tests: sock_test.sh (TESTFLAGS: -DPVRD_TEST etc.).
CC ?= cc
OUT ?= .
TESTFLAGS ?=
LTO ?= -flto=auto -ffunction-sections	# link-time optimisation and per-function sections (make LTO= turns it off)
comma := ,
CFLAGS_OPT = -Os -fno-asynchronous-unwind-tables $(LTO)
LDFLAGS ?= -s $(if $(LTO),$(LTO) -Wl$(comma)--gc-sections)
LDLIBS ?= -lpthread
SRC = pvrd.c rec.c ts.c ../common/ctl.c ../common/fmt.c ../aliplay/daemon/pfmt.c
# the daemon's own malloc and mmap (common/arena.h), built without LTO: the definitions must stay as they are.
# make ARENA= : without (the host tests: the sanitizers bring their own)
ARENA ?= arena.o arena_malloc.o
WRAP = $(if $(ARENA),-Wl$(comma)--wrap=__mmap -Wl$(comma)--wrap=__munmap -Wl$(comma)--wrap=__unmapself)
HDR = pvrd.h proto.h rec.h ts.h ../common/ctl.h ../common/fmt.h ../aliplay/daemon/pfmt.h ../common/tskey.h
INC = -I. -I../common
all: pvrd
$(ARENA): %.o: ../common/%.c ../common/arena.h
	$(CC) -Wall -Wextra -Os -ffunction-sections -c -o $@ $<
pvrd: $(SRC) $(HDR) ../common/arena_use.h $(ARENA)
	$(CC) -Wall -Wextra $(INC) $(TESTFLAGS) $(CFLAGS_OPT) -o $@ $(SRC) $(ARENA) $(LDFLAGS) $(WRAP) $(LDLIBS)
install: all
	cp pvrd $(OUT)/pvrd
clean:
	rm -f pvrd arena.o arena_malloc.o
.PHONY: all install clean
