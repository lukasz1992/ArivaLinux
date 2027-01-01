/*
 * BearSSL's own CBC records feed the MAC piece by piece, which the hash engine
 * cannot do, so these records are done here: whole, with the engine for both
 * the MAC and the cipher. TLS 1.1 and 1.2 only (an IV in every record).
 *
 * The check of a received record does not run in constant time. This client
 * sends nothing secret and checks no certificate either.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include "alicrypto.h"
#include "tlshw.h"

#define MAC_MAX 32

/* lives in the engine's per-direction record context */
struct rec {
	const void *vtable;
	uint64_t seq;
	unsigned char key[32], mac_key[MAC_MAX];
	int key_len, mac_len;
};

_Static_assert(sizeof(struct rec) <= sizeof(br_sslrec_in_cbc_context), "record context");
_Static_assert(sizeof(struct rec) <= sizeof(br_sslrec_out_cbc_context), "record context");

static void rec_init(struct rec *r, const void *bc_key, size_t bc_key_len, const void *mac_key, size_t mac_key_len,
		     size_t mac_out_len)
{
	r->seq = 0;
	memset(r->key, 0, sizeof(r->key));
	/* anything else fails at the first record */
	r->mac_len = (bc_key_len == 16 || bc_key_len == 32) && mac_key_len <= MAC_MAX && (mac_out_len == 20 || mac_out_len == 32) ?
		     (int)mac_out_len : 0;
	if (!r->mac_len)
		return;
	r->key_len = bc_key_len;
	memcpy(r->key, bc_key, bc_key_len);
	memset(r->mac_key, 0, sizeof(r->mac_key));
	memcpy(r->mac_key, mac_key, mac_key_len);
}

/* HMAC over sequence number, header and data */
static int rec_mac(struct rec *r, int type, unsigned version, const void *data, size_t len, unsigned char *out)
{
	unsigned char pad[64], head[13], inner[MAC_MAX];
	struct iovec v[3];
	int i;

	for (i = 0; i < 8; i++)
		head[i] = r->seq >> (56 - 8 * i);
	head[8] = type;
	head[9] = version >> 8;
	head[10] = version;
	head[11] = len >> 8;
	head[12] = len;
	memset(pad, 0x36, sizeof(pad));
	for (i = 0; i < r->mac_len; i++)
		pad[i] ^= r->mac_key[i];
	v[0] = (struct iovec){ pad, sizeof(pad) };
	v[1] = (struct iovec){ head, sizeof(head) };
	v[2] = (struct iovec){ (void *)data, len };
	if (ali_sha(r->mac_len, v, len ? 3 : 2, inner))
		return -1;
	for (i = 0; i < 64; i++)
		pad[i] ^= 0x36 ^ 0x5C;
	v[1] = (struct iovec){ inner, r->mac_len };
	return ali_sha(r->mac_len, v, 2, out);
}

static void in_init(const br_sslrec_in_cbc_class **ctx, const br_block_cbcdec_class *bc_impl, const void *bc_key,
		    size_t bc_key_len, const br_hash_class *dig_impl, const void *mac_key, size_t mac_key_len,
		    size_t mac_out_len, const void *iv)
{
	(void)bc_impl, (void)dig_impl, (void)iv;
	rec_init((struct rec *)(void *)ctx, bc_key, bc_key_len, mac_key, mac_key_len, mac_out_len);
	*ctx = &tlshw_in_cbc;
}

static int in_check_length(const br_sslrec_in_class *const *ctx, size_t len)
{
	const struct rec *r = (const void *)ctx;

	/* IV, then at least the MAC and the padding length, in whole blocks */
	return !(len % 16) && len >= 16 + (size_t)((r->mac_len + 16) & ~15) && len <= 16 + 16384 + 256 + MAC_MAX;
}

static unsigned char *in_decrypt(const br_sslrec_in_class **ctx, int type, unsigned version, void *payload, size_t *len)
{
	struct rec *r = (void *)ctx;
	unsigned char *iv = payload, *p = iv + 16, chain[16], mac[MAC_MAX];
	size_t n = *len - 16, pad, i, data;

	if (!r->mac_len)
		return NULL;
	memcpy(chain, iv, 16);
	if (ali_aes(ALI_CBC, 1, r->key, r->key_len, chain, p, n))
		return NULL;
	pad = p[n - 1];
	if (pad + 1 + r->mac_len > n)
		return NULL;
	for (i = n - 1 - pad; i < n; i++)
		if (p[i] != pad)
			return NULL;
	data = n - 1 - pad - r->mac_len;
	if (data > 16384 || rec_mac(r, type, version, p, data, mac) || memcmp(mac, p + data, r->mac_len))
		return NULL;
	r->seq++;
	*len = data;
	return p;
}

static void out_init(const br_sslrec_out_cbc_class **ctx, const br_block_cbcenc_class *bc_impl, const void *bc_key,
		     size_t bc_key_len, const br_hash_class *dig_impl, const void *mac_key, size_t mac_key_len,
		     size_t mac_out_len, const void *iv)
{
	(void)bc_impl, (void)dig_impl, (void)iv;
	rec_init((struct rec *)(void *)ctx, bc_key, bc_key_len, mac_key, mac_key_len, mac_out_len);
	*ctx = &tlshw_out_cbc;
}

/* the plaintext starts behind the IV; MAC and padding go behind it */
static void out_max_plaintext(const br_sslrec_out_class *const *ctx, size_t *start, size_t *end)
{
	const struct rec *r = (const void *)ctx;
	size_t len;

	*start += 16;
	len = (*end - *start) & ~(size_t)15;
	len -= r->mac_len + 1;
	if (len > 16384)
		len = 16384;
	*end = *start + len;
}

static unsigned char *out_encrypt(const br_sslrec_out_class **ctx, int type, unsigned version, void *plaintext,
				  size_t *len)
{
	struct rec *r = (void *)ctx;
	unsigned char *p = plaintext, *head = p - 16 - 5, chain[16];
	size_t n = *len, pad;
	int f = open("/dev/urandom", O_RDONLY | O_CLOEXEC), ok;

	ok = f >= 0 && read(f, p - 16, 16) == 16;
	if (f >= 0)
		close(f);
	/* a record that cannot be protected goes out as garbage the server refuses, never as plaintext */
	if (!ok || !r->mac_len || rec_mac(r, type, version, p, n, p + n))
		memset(p - 16, 0, 16 + n + r->mac_len);
	n += r->mac_len;
	pad = 16 - n % 16;
	memset(p + n, pad - 1, pad);
	n += pad;
	memcpy(chain, p - 16, 16);
	if (ali_aes(ALI_CBC, 0, r->key, r->key_len, chain, p, n))
		memset(p, 0, n);
	r->seq++;
	n += 16;
	head[0] = type;
	head[1] = version >> 8;
	head[2] = version;
	head[3] = n >> 8;
	head[4] = n;
	*len = n + 5;
	return head;
}

const br_sslrec_in_cbc_class tlshw_in_cbc = {
	{ sizeof(struct rec), in_check_length, in_decrypt }, in_init
};

const br_sslrec_out_cbc_class tlshw_out_cbc = {
	{ sizeof(struct rec), out_max_plaintext, out_encrypt }, out_init
};

/* --- CTR for GCM --------------------------------------------------------------------------------------------- */

struct ctr_keys {
	const br_block_ctr_class *vtable;
	unsigned char key[32];
	int len;
};

_Static_assert(sizeof(struct ctr_keys) <= sizeof(br_aes_gen_ctr_keys), "key context");

static void ctr_init(const br_block_ctr_class **ctx, const void *key, size_t len)
{
	struct ctr_keys *k = (void *)ctx;

	k->vtable = &tlshw_ctr;
	k->len = len == 16 || len == 32 ? (int)len : 0;
	memcpy(k->key, key, k->len);
}

static uint32_t ctr_run(const br_block_ctr_class *const *ctx, const void *iv, uint32_t cc, void *data, size_t len)
{
	const struct ctr_keys *k = (const void *)ctx;
	unsigned char block[16];

	memcpy(block, iv, 12);
	block[12] = cc >> 24;
	block[13] = cc >> 16;
	block[14] = cc >> 8;
	block[15] = cc;
	if (!k->len || ali_aes(ALI_CTR, 0, k->key, k->len, block, data, len))
		memset(data, 0, len);		/* the tag will not match */
	return cc + (len + 15) / 16;
}

const br_block_ctr_class tlshw_ctr = { sizeof(struct ctr_keys), 16, 4, ctr_init, ctr_run };
