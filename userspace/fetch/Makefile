# fetch: the HTTP(S) client library for the application (BearSSL): linked into application, no program of its own
#   make CC=<cc> BEARSSL=<built bearssl>      make host BEARSSL=<bearssl built with gcc> (test objects)
CC ?= mipsel-sdk-cc
BEARSSL ?= ../../dl/bearssl
OUT ?= .
# as networkd: the integer-only snprintf of aliplayerd (musl's printf brings floating point with it), and LTO
PFMT = ../aliplay/daemon
CFLAGS_OPT ?= -Os -flto=auto -ffunction-sections
SRC = fetch.c http.c alicrypto.c tlshw.c remote.c

all: $(SRC:.c=.o)

%.o: %.c http.h fetchlib.h alicrypto.h tlshw.h
	$(CC) -Wall -Wextra -D_GNU_SOURCE $(CFLAGS_OPT) -include $(PFMT)/pfmt.h -I$(BEARSSL)/inc -c -o $@ $<

# not on the box: the application compiles these sources in (fetchlib.h)
install:

# objects for host-side tests of the application, with ALICRYPTO_ANY
host:
	cc -Wall -Wextra -g -D_GNU_SOURCE -DALICRYPTO_ANY -I$(BEARSSL)/inc -c $(SRC)

clean:
	rm -f $(SRC:.c=.o)

.PHONY: all install host clean
