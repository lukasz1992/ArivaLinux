/*
 * /dev/alice (kernel: drivers/crypto/ali-dsc.c). There is no falling back to
 * software. ALICRYPTO_ANY (the PC build of the tests) has no such device and
 * takes BearSSL's AES and SHA.
 */
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include "alicrypto.h"

#ifdef ALICRYPTO_ANY
#include <bearssl.h>

int ali_aes(int mode, int decrypt, const unsigned char *key, size_t keylen, unsigned char iv[16],
	    void *data, size_t len)
{
	if (mode == ALI_CBC && decrypt) {
		br_aes_ct_cbcdec_keys k;

		br_aes_ct_cbcdec_init(&k, key, keylen);
		br_aes_ct_cbcdec_run(&k, iv, data, len);
	} else if (mode == ALI_CBC) {
		br_aes_ct_cbcenc_keys k;

		br_aes_ct_cbcenc_init(&k, key, keylen);
		br_aes_ct_cbcenc_run(&k, iv, data, len);
	} else if (mode == ALI_CTR) {
		br_aes_ct_ctr_keys k;
		uint32_t cc = (uint32_t)iv[12] << 24 | iv[13] << 16 | iv[14] << 8 | iv[15];

		br_aes_ct_ctr_init(&k, key, keylen);
		br_aes_ct_ctr_run(&k, iv, cc, data, len);
	} else {
		return -1;
	}
	return 0;
}

int ali_sha(int size, const struct iovec *v, int n, unsigned char *out)
{
	const br_hash_class *h = size == 20 ? &br_sha1_vtable : &br_sha256_vtable;
	br_hash_compat_context x;
	int k;

	h->init(&x.vtable);
	for (k = 0; k < n; k++)
		h->update(&x.vtable, v[k].iov_base, v[k].iov_len);
	h->out(&x.vtable, out);
	return 0;
}
#else
#include "../../kernel/files/include/uapi/linux/alice.h"

static int alice(void)
{
	static int fd = -1;

	if (fd < 0) {
		int got = open("/dev/alice", O_RDWR | O_CLOEXEC);

		/* two threads at once: one descriptor stays */
		if (got >= 0 && !__sync_bool_compare_and_swap(&fd, -1, got))
			close(got);
	}
	return fd;
}

int ali_aes(int mode, int decrypt, const unsigned char *key, size_t keylen, unsigned char iv[16],
	    void *data, size_t len)
{
	struct alice_aes a = { .mode = mode, .decrypt = decrypt, .data = (uintptr_t)data, .len = len,
			       .keylen = keylen };

	if (keylen > sizeof(a.key))
		return -1;
	memcpy(a.key, key, keylen);
	if (mode != ALI_ECB)
		memcpy(a.iv, iv, 16);
	if (alice() < 0 || ioctl(alice(), ALICE_AES, &a))
		return -1;
	if (mode != ALI_ECB)
		memcpy(iv, a.iv, 16);
	return 0;
}

int ali_sha(int size, const struct iovec *v, int n, unsigned char *out)
{
	struct alice_sha h = { .size = size, .n = n };
	int i;

	if (n > ALICE_PIECES)
		return -1;
	for (i = 0; i < n; i++) {
		h.piece[i].data = (uintptr_t)v[i].iov_base;
		h.piece[i].len = v[i].iov_len;
	}
	if (alice() < 0 || ioctl(alice(), ALICE_SHA, &h))
		return -1;
	memcpy(out, h.out, size);
	return 0;
}
#endif
