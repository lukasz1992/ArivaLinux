# aliupdate: flash update from a local file through the writable MTD partitions (chunks matched to partitions by name)
CC ?= cc
OUT ?= .
SRC = aliupdate.c ../networkd/out.c ../aliplay/daemon/pfmt.c
aliupdate: $(SRC) ../networkd/out.h
	$(CC) -Wall -Wextra -I../networkd -o $@ $(SRC)
install: aliupdate
	cp aliupdate $(OUT)/aliupdate
clean:
	rm -f aliupdate
# host test of the rootfs handling (real aliupdate.c, synthetic images; touches no device)
test:
	sh test/run_host_test.sh
.PHONY: install clean test
