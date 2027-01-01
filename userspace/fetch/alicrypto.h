/* alicrypto: AES-128/256 and SHA of the DSC engine, through /dev/alice (kernel: drivers/crypto/ali-dsc.c) */
#ifndef ALICRYPTO_H
#define ALICRYPTO_H

#include <stddef.h>
#include <sys/uio.h>

enum { ALI_ECB, ALI_CBC, ALI_CTR };

/* in place (no copy when data is on a 16 byte boundary); iv (CBC, CTR) is left as the next call needs it; 0 or -1 (no engine) */
int ali_aes(int mode, int decrypt, const unsigned char *key, size_t keylen, unsigned char iv[16],
	    void *data, size_t len);

/* SHA-1 (size 20) or SHA-256 (size 32) of the pieces; 0 or -1 */
int ali_sha(int size, const struct iovec *v, int n, unsigned char *out);

#endif
