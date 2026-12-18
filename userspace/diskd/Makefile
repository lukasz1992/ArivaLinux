# diskd (the disk daemon) and disk (its test client of the control socket)
# (SDK: scripts/20-userspace.sh -> make CC=... OUT=... install; diskd is moved to sbin/; disk, the host tests' client,
# is not installed: on the box use alisocket, userspace/alisocket)
#   make            diskd and disk for the target (CC from the SDK stage, else cc)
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
SRC = diskd.c probe.c job.c util.c
HDR = probe.h job.h proto.h util.h
all: diskd disk
diskd: $(SRC) $(HDR)
	$(CC) $(WARN) $(CFLAGS_OPT) -o $@ $(SRC) $(LDFLAGS) $(LDLIBS)
disk: disk.c proto.h
	$(CC) $(WARN) $(CFLAGS_OPT) -o $@ disk.c $(LDFLAGS)
install: all
	cp diskd $(OUT)/diskd
test:
	./sock_test.sh
clean:
	rm -f diskd disk
.PHONY: all install test clean
