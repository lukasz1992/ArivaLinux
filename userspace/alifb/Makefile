# alifb: picture tester for the ALi HDMI output (test patterns on /dev/fbN, ali-hdmi sysfs, EDID decode)
CC ?= cc
OUT ?= .
alifb: alifb.c
	$(CC) -Wall -Wextra -O2 -s -o $@ alifb.c
install: alifb
	cp alifb $(OUT)/alifb
clean:
	rm -f alifb
.PHONY: install clean
