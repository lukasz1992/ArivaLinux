# networkd: network manager + network, the host-test client of its control socket (not installed: on the box use
# alisocket, userspace/alisocket)
# (SDK: scripts/20-userspace.sh -> make CC=... OUT=... BEARSSL=... install; networkd is moved to sbin/)
CC ?= cc
OUT ?= .
BEARSSL ?= ../../dl/bearssl
# WPA3-SAE (AKM 8, group 19, hunting-and-pecking and H2E, anti-clogging token, PMF) and OWE (AKM 18, RFC 8110,
# group 19) are always built in: wpa3.c, owe.c and the P-256 helpers ec.c (ec.c uses BearSSL's i31 integer code,
# src/inner.h, hence -I$(BEARSSL)/src)
SRC = networkd.c wpa.c wpa3.c owe.c ec.c nl.c netcfg.c dhcp.c out.c ctl.c
HDR = wpa.h wpa3.h owe.h ec.h nl.h netcfg.h dhcp.h out.h ctl.h proto.h
# snprintf / vsnprintf of networkd.c come from the integer-only formatter of aliplayerd (musl's printf pulls in about
# 22 kB of floating point and formatting code that nothing here uses); the host tests use the library's
PFMT = ../aliplay/daemon
all: networkd network
LTO ?= -flto=auto -ffunction-sections	# link-time optimisation and per-function sections (make LTO= turns it off)
comma := ,
CFLAGS_OPT = -Os $(LTO)
LDFLAGS ?= -s $(if $(LTO),$(LTO) -Wl$(comma)--gc-sections)

networkd: $(SRC) $(HDR) $(PFMT)/pfmt.c $(PFMT)/pfmt.h
	$(CC) -Wall -Wextra $(CFLAGS_OPT) -include $(PFMT)/pfmt.h -I$(BEARSSL)/inc -I$(BEARSSL)/src -o $@ $(SRC) $(PFMT)/pfmt.c $(BEARSSL)/libbearssl.a $(LDFLAGS)
network: network.c proto.h
	$(CC) -Wall -Wextra -Os -o $@ network.c
install: networkd
	cp networkd $(OUT)/networkd
# host tests of the WPA2 core: make test HOSTBEARSSL=<bearssl built with gcc> EAPOL=<eapol.bin>
test: test_wpa.c wpa.c wpa.h
	cc -Wall -Wextra -I. -I$(HOSTBEARSSL)/inc -o test_wpa test_wpa.c wpa.c $(HOSTBEARSSL)/libbearssl.a
	./test_wpa $(EAPOL)
# host tests of the OWE / SAE code (EC helpers, OWE element and PMK, SAE PWE/commit/confirm, AKM mask, M3 RSN IE)
# and of networkd's WPA3 / OWE policy (test_policy.c: fallback, ranking, roaming, labels, CONNECT event):
#   make test-ext HOSTBEARSSL=<bearssl built with gcc, with its src/ dir next to inc/>
test-ext: test_ext.c test_policy.c $(SRC) $(HDR)
	cc -Wall -Wextra -I. -I$(HOSTBEARSSL)/inc -I$(HOSTBEARSSL)/src -o test_ext \
		test_ext.c ec.c owe.c wpa3.c wpa.c $(HOSTBEARSSL)/libbearssl.a
	./test_ext
	cc -Wall -Wextra -I. -I$(HOSTBEARSSL)/inc -I$(HOSTBEARSSL)/src -o test_policy \
		test_policy.c $(filter-out networkd.c,$(SRC)) $(HOSTBEARSSL)/libbearssl.a
	./test_policy
clean:
	rm -f networkd network test_wpa test_ext test_policy
.PHONY: all install test test-ext clean
