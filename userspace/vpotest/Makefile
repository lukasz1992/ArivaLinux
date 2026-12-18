# vpotest: exercises the video layer (/dev/alivpo): still picture, flip timing, moving window
CC ?= cc
OUT ?= .
vpotest: vpotest.c ali-vpo.h
	$(CC) -Wall -Wextra -O2 -s -o $@ vpotest.c -lm
install: vpotest
	cp vpotest $(OUT)/vpotest
clean:
	rm -f vpotest
.PHONY: install clean
