CC ?= cc
OUT ?= .
SRC = m2vplay.c avc.c avc_dpb.c hwdbg.c ring.c disp.c
HDR = ali-ve.h ali-vpo.h avc_dpb.h hwdbg.h ring.h disp.h
m2vplay: $(SRC) $(HDR)
	$(CC) -Wall -Wextra -O2 -s -o $@ $(SRC)
install: m2vplay
	cp m2vplay $(OUT)/m2vplay
clean:
	rm -f m2vplay
.PHONY: install clean
