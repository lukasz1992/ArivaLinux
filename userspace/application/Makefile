# application: the receiver's main application (television, recording, media, internet radio and television, set-up); resources in res/
all: application
CC ?= cc
OUT ?= .
# fetch (HTTP, TLS, HLS) runs in threads of the application: no process is started for a request
FETCH = ../fetch/fetch.c ../fetch/http.c ../fetch/tlshw.c ../fetch/alicrypto.c ../fetch/remote.c
FETCH_HDR = ../fetch/fetchlib.h ../fetch/http.h ../fetch/tlshw.h ../fetch/alicrypto.h ../fetch/remote.h
BEARSSL ?= ../../dl/bearssl
GFX = gfx/gfx.c gfx/anim.c gfx/font.c gfx/shape.c
APP = app/main.c app/mem.c app/ui.c app/widgets.c app/pages.c app/screens.c app/db.c app/tv.c app/rec.c app/web.c app/rakuten.c app/json.c app/tvp.c app/arte.c app/websub.c svc/net.c svc/web.c svc/netd.c svc/display.c svc/panel.c app/netset.c app/fastscan.c app/logo.c logo/fetch.c logo/carousel.c logo/map.c logo/ts.c logo/png.c logo/inflate.c logo/lgenc.c logo/lgdec.c logo/mem.c app/keep.c app/zone.c app/lang.c app/system.c svc/tee.c svc/sock.c svc/player.c svc/disk.c svc/softcam.c dvb/psi.c dvb/scan.c dvb/text.c dvb/ttx.c dvb/epg.c dvb/sub.c
HDR = app/mem.h app/logo.h $(wildcard logo/*.h) gfx/gfx.h gfx/soft.h gfx/shape.h app/ui.h app/db.h app/tv.h app/rec.h app/zone.h app/rakuten.h app/json.h app/tvp.h app/arte.h app/websub.h svc/tee.h svc/sock.h svc/disk.h svc/player.h svc/softcam.h svc/net.h svc/web.h svc/netd.h svc/display.h svc/panel.h dvb/dvb.h dvb/epg.h dvb/sub.h dvb/ttx.h tables/charsets.h tables/teletext.h tables/iso6937.h tables/arabic.h
# for size: LTO, and the integer-only printf / scanf (app/fmt.h) instead of the library's
PFMT = ../aliplay/daemon
# its own malloc and mmap (../common/arena.h), without LTO: the definitions must stay as they are
ARENA = arena.o arena_malloc.o
WRAP = -Wl,--wrap=__mmap,--wrap=__munmap,--wrap=__unmapself
$(ARENA): %.o: ../common/%.c ../common/arena.h
	$(CC) -Wall -Wextra -Os -ffunction-sections -c -o $@ $<
SMALL = -flto=auto -ffunction-sections -fdata-sections -include app/fmt.h
application: $(APP) dvb/fe.c dvb/fe_net.c dvb/fe_net.h $(GFX) gfx/gfx_fb.c $(HDR) app/fmt.c app/fmt.h $(PFMT)/pfmt.c $(FETCH) $(FETCH_HDR) $(ARENA) ../common/arena_use.h
	$(CC) -Wall -Wextra -Wno-missing-field-initializers $(CFLAGS) -Os -fno-asynchronous-unwind-tables -s $(SMALL) -I$(BEARSSL)/inc -D_GNU_SOURCE -Wl,--gc-sections -o $@ $(APP) app/fmt.c $(PFMT)/pfmt.c dvb/fe.c dvb/fe_net.c $(GFX) gfx/gfx_fb.c $(FETCH) $(ARENA) $(BEARSSL)/libbearssl.a $(LDFLAGS) $(WRAP) -lpthread
install: application
	cp application $(OUT)/application
	mkdir -p $(OUT)/../usr/share/application
	cp res/font.bin res/transponders.txt res/operators.txt res/zones.txt res/stations.txt res/keyboard.txt $(OUT)/../usr/share/application/
	mkdir -p $(OUT)/../usr/share/application/lang
	cp res/lang/*.txt $(OUT)/../usr/share/application/lang/
clean:
	rm -f application $(ARENA) application-host

# "make host" builds the application for the PC (renders frames with GFX_DUMP=DIR).
# The font is built by tools/mkfont.py (needs Pillow) and kept in res/.
host: application-host
application-host: $(APP) dvb/fe_file.c $(GFX) gfx/gfx_host.c $(HDR) $(FETCH) $(FETCH_HDR)
	$(CC) -Wall -Wextra -Wno-missing-field-initializers -O2 -g -DGFX_HOST -DALICRYPTO_ANY -I$(BEARSSL)/inc -o $@ $(APP) dvb/fe_file.c $(GFX) gfx/gfx_host.c $(FETCH) $(BEARSSL)/build/libbearssl.a -lpthread
.PHONY: all install clean host
