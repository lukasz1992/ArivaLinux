# application: the receiver's main application (only a test for now: front panel text, LEDs, brightness through sysfs)
CC ?= cc
OUT ?= .
application: application.c
	$(CC) -Wall -Wextra -Os -fno-asynchronous-unwind-tables -s -Wl,--gc-sections -o $@ application.c
install: application
	cp application $(OUT)/application
clean:
	rm -f application
.PHONY: install clean
