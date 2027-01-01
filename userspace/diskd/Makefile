# diskd, the disk daemon.  Its control socket is /run/diskd.sock (proto.h); the application is its client
# (SDK: scripts/20-userspace.sh -> make CC=... OUT=... install; diskd is moved to sbin/)
#   make            diskd for the target (CC from the SDK stage, else cc)
#   make install    copy diskd to $(OUT)
#   make test       host tests (sock_test.sh): builds with ASan/UBSan and runs the socket tests
#   make LTO=       a build without link-time optimisation (the default is as in userspace/aliplay)
CC ?= cc
OUT ?= .
WARN = -Wall -Wextra -pedantic
LTO ?= -flto=auto -ffunction-sections	# link-time optimisation and per-function sections (make LTO= turns it off)
comma := ,
CFLAGS_OPT = -Os -fno-asynchronous-unwind-tables $(LTO)
LDFLAGS ?= -s $(if $(LTO),$(LTO) -Wl$(comma)--gc-sections)
LDLIBS ?= -lpthread
SRC = diskd.c probe.c job.c util.c ../common/fmt.c ../aliplay/daemon/pfmt.c ../common/mounts.c
HDR = probe.h job.h proto.h util.h ../common/fmt.h ../aliplay/daemon/pfmt.h ../common/mounts.h
all: diskd
diskd: $(SRC) $(HDR)
	$(CC) $(WARN) -I. -I../common $(CFLAGS_OPT) -o $@ $(SRC) $(LDFLAGS) $(LDLIBS)
install: all
	cp diskd $(OUT)/diskd
test:
	./sock_test.sh
clean:
	rm -f diskd
.PHONY: all install test clean
