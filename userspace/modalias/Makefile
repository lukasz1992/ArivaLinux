# modalias: kernel uevent helper that loads the modules matching a device alias (replaces the modalias-helper script)
CC ?= cc
OUT ?= .
modalias: modalias.c
	$(CC) -Wall -Wextra -O2 -s -o $@ modalias.c
install: modalias
	cp modalias $(OUT)/modalias
clean:
	rm -f modalias
.PHONY: install clean
