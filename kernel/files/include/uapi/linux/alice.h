/* /dev/alice: AES-128/256 and SHA of the ALi C3503D DSC engine (drivers/crypto/ali-dsc.c) */
#ifndef _UAPI_LINUX_ALICE_H
#define _UAPI_LINUX_ALICE_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define ALICE_ECB	0
#define ALICE_CBC	1
#define ALICE_CTR	2

#define ALICE_SHA_MAX	(20 * 1024)	/* one message, all pieces together */
#define ALICE_PIECES	3

/*
 * In place. ECB and CBC: len a multiple of 16. CBC and CTR leave iv as the next
 * call needs it. A buffer on a 16 byte boundary is not copied.
 */
struct alice_aes {
	__u32 mode, decrypt;
	__u32 keylen;			/* 16 or 32 */
	__u8 key[32], iv[16];
	__u32 data, len;
};

struct alice_sha {
	__u32 size;			/* 20: SHA-1, 32: SHA-256 */
	__u32 n;
	struct {
		__u32 data, len;
	} piece[ALICE_PIECES];
	__u8 out[32];
};

#define ALICE_AES	_IOWR('A', 1, struct alice_aes)
#define ALICE_SHA	_IOWR('A', 2, struct alice_sha)

#endif
