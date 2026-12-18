# networkd: network manager + network, the host-test client of its control socket (not installed: on the box use
# alisocket, userspace/alisocket)
# (SDK: scripts/20-userspace.sh -> make CC=... OUT=... BEARSSL=... install; networkd is moved to sbin/)
CC ?= cc
OUT ?= .
BEARSSL ?= ../../dl/bearssl
SRC = networkd.c wpa.c nl.c netcfg.c dhcp.c out.c ctl.c
HDR = wpa.h nl.h netcfg.h dhcp.h out.h ctl.h proto.h
# optional, compile-time (default off: the plain WPA2-PSK build):
#   WPA3=1  WPA3-SAE (AKM 8, group 19, hunting-and-pecking and H2E, anti-clogging token, PMF) and
#           OWE (AKM 18, RFC 8110, group 19): wpa3.c, owe.c and the P-256 helpers ec.c
WPA3 ?= 0
XDEF =
XSRC =
XHDR =
ifeq ($(WPA3),1)
XDEF += -DNETWORKD_WPA3 -DNETWORKD_OWE
XSRC += wpa3.c owe.c ec.c
XHDR += wpa3.h owe.h ec.h
XINC = -I$(BEARSSL)/src			# ec.c uses BearSSL's i31 integer code (src/inner.h)
endif
all: networkd network
networkd: $(SRC) $(HDR) $(XSRC) $(XHDR)
	$(CC) -Wall -Wextra $(XDEF) -I$(BEARSSL)/inc $(XINC) -o $@ $(SRC) $(XSRC) $(BEARSSL)/libbearssl.a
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
test-ext: test_ext.c test_policy.c $(SRC) $(HDR) wpa3.c wpa3.h owe.c owe.h ec.c ec.h
	cc -Wall -Wextra -DNETWORKD_OWE -DNETWORKD_WPA3 -I. -I$(HOSTBEARSSL)/inc -I$(HOSTBEARSSL)/src -o test_ext \
		test_ext.c ec.c owe.c wpa3.c wpa.c $(HOSTBEARSSL)/libbearssl.a
	./test_ext
	cc -Wall -Wextra -DNETWORKD_OWE -DNETWORKD_WPA3 -I. -I$(HOSTBEARSSL)/inc -I$(HOSTBEARSSL)/src -o test_policy \
		test_policy.c $(filter-out networkd.c,$(SRC)) wpa3.c owe.c ec.c $(HOSTBEARSSL)/libbearssl.a
	./test_policy
clean:
	rm -f networkd network test_wpa test_ext test_policy
.PHONY: all install test test-ext clean
