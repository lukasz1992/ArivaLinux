CC ?= cc
OUT ?= .
# printf and snprintf are the integer-only formatter of aliplay/daemon/pfmt.c (the library's pulls in soft-float code)
PFMT = ../aliplay/daemon
LTO ?= -flto=auto -ffunction-sections	# link-time optimisation (make LTO= turns it off)
comma := ,
initd: initd.c ../common/mounts.c ../common/mounts.h $(PFMT)/pfmt.c $(PFMT)/pfmt.h
	$(CC) -Wall -Wextra -Os -fno-asynchronous-unwind-tables $(LTO) -include $(PFMT)/pfmt.h -o $@ initd.c ../common/mounts.c $(PFMT)/pfmt.c \
		-s $(if $(LTO),$(LTO) -Wl$(comma)--gc-sections)
install: initd
	cp initd $(OUT)/initd
clean:
	rm -f initd
.PHONY: install clean
