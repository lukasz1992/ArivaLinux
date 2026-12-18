# alisocket: the test client of the daemons' control sockets (aliplayerd, diskd, networkd, pvrd); README.md lists
# their commands.  A diagnostic tool (sdk.conf USERSPACE_DIAG): built into dist/<board>/diag, not into the image.
#   make            alisocket for the target (CC from the SDK stage, else cc)
#   make install    copy it to $(OUT)
CC ?= cc
OUT ?= .
WARN = -Wall -Wextra -pedantic
LTO ?= -flto=auto -ffunction-sections
comma := ,
CFLAGS_OPT = -Os -fno-asynchronous-unwind-tables $(LTO)
LDFLAGS ?= -s $(if $(LTO),$(LTO) -Wl$(comma)--gc-sections)

all: alisocket
alisocket: alisocket.c
	$(CC) $(WARN) $(CFLAGS_OPT) -o $@ alisocket.c $(LDFLAGS)
install: all
	cp alisocket $(OUT)/alisocket
clean:
	rm -f alisocket
.PHONY: all install clean
