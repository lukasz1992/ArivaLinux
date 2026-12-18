/*
 * ec.c - P-256 helpers shared by OWE and SAE, on BearSSL: point multiplication (EC_P256, ec.h),
 * modular arithmetic mod p and mod n (the i31 integer code from BearSSL's src/inner.h, linked from
 * libbearssl.a), HKDF-SHA256.  Field operations use Montgomery form internally; the public functions
 * take and return ordinary integers.  Built only with OWE=1 or WPA3=1.
 */
#include <string.h>
#include <bearssl.h>
#include "inner.h"
#include "ec.h"

struct ec_mod ec_p, ec_n;
static int inited;
static const char P_HEX[] = "FFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF";
static const char N_HEX[] = "FFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551";
static const char B_HEX[] = "5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B";

static uint8_t hexv(char c)
{
	return (uint8_t)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
}

static void from_hex(uint8_t *o, const char *h, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		o[i] = (uint8_t)(hexv(h[2 * i]) << 4 | hexv(h[2 * i + 1]));
}

static void mod_init(struct ec_mod *c, const char *hex)
{
	uint8_t b[32];
	ec_int one;

	from_hex(b, hex, 32);
	br_i31_decode(c->m, b, 32);
	c->m0i = br_i31_ninv31(c->m[1]);
	br_i31_zero(one, c->m[0]);
	one[1] = 1;
	br_i31_to_monty(one, c->m);		/* R mod m */
	memcpy(c->r2, one, sizeof(one));
	br_i31_to_monty(c->r2, c->m);		/* R^2 mod m */
}

void ec_init(void)
{
	if (inited)
		return;
	inited = 1;
	mod_init(&ec_p, P_HEX);
	mod_init(&ec_n, N_HEX);
}

void ec_mm(const struct ec_mod *c, uint32_t *d, const uint32_t *a, const uint32_t *b)
{
	ec_int t;

	br_i31_montymul(t, a, b, c->m, c->m0i);		/* a*b/R */
	br_i31_montymul(d, t, c->r2, c->m, c->m0i);	/* a*b */
}

void ec_madd(const struct ec_mod *c, uint32_t *d, const uint32_t *a, const uint32_t *b)
{
	uint32_t br;

	if (d != a)
		memcpy(d, a, sizeof(ec_int));
	br_i31_add(d, b, 1);
	br = br_i31_sub(d, c->m, 0);		/* d < m: no subtraction */
	br_i31_sub(d, c->m, 1 - br);
}

void ec_msub(const struct ec_mod *c, uint32_t *d, const uint32_t *a, const uint32_t *b)
{
	uint32_t br;

	if (d != a)
		memcpy(d, a, sizeof(ec_int));
	br = br_i31_sub(d, b, 1);
	br_i31_add(d, c->m, br);
}

void ec_mod_load(const struct ec_mod *c, uint32_t *x, const uint8_t *b, size_t len)
{
	br_i31_decode_reduce(x, b, len, c->m);
}

void ec_mod_store(uint8_t *b, size_t len, const uint32_t *x)
{
	br_i31_encode(b, len, x);
}

uint32_t ec_mod_zero(const uint32_t *x)
{
	return br_i31_iszero(x);
}

/* k in [1, n-1] from 32 random bytes; retried on the (rare) out-of-range values */
int ec_scalar(uint8_t k[EC_SCALAR], int (*rnd)(uint8_t *, size_t))
{
	int t;

	ec_init();
	for (t = 0; t < 16; t++) {
		ec_int x;

		if (rnd(k, EC_SCALAR))
			return -1;
		if (br_i31_decode_mod(x, k, EC_SCALAR, ec_n.m) && !ec_mod_zero(x))
			return 0;
	}
	return -1;
}

int ec_pubkey(const uint8_t k[EC_SCALAR], uint8_t pub[EC_POINT])
{
	ec_init();
	return EC_P256.mulgen(pub, k, EC_SCALAR, BR_EC_secp256r1) == EC_POINT ? 0 : -1;
}

int ec_ecdh(const uint8_t k[EC_SCALAR], const uint8_t peer[EC_POINT], uint8_t x[EC_SCALAR])
{
	uint8_t pt[EC_POINT];

	ec_init();
	if (!ec_on_curve(peer))
		return -1;
	memcpy(pt, peer, EC_POINT);
	if (!EC_P256.mul(pt, EC_POINT, k, EC_SCALAR, BR_EC_secp256r1))
		return -1;
	memcpy(x, pt + 1, EC_SCALAR);
	return 0;
}

void ec_fpow(uint32_t *x, const uint8_t e[32])
{
	uint32_t tmp[18 * 10];			/* room for a 4-bit window: ~30% fewer instructions than br_i31_modpow */

	ec_init();
	br_i31_modpow_opt(x, e, 32, ec_p.m, ec_p.m0i, tmp, sizeof(tmp) / sizeof(tmp[0]));
}

/* p = 3 (mod 4): sqrt(a) = a^((p+1)/4); returns 1 if a is a square (the work is the same either way) */
uint32_t ec_sqrt(const uint32_t *a, uint32_t *r)
{
	ec_int s, sq;
	uint8_t e[32], t[32], b[32], c[32], d = 0;
	int i, k, carry = 1;

	ec_init();
	from_hex(t, P_HEX, 32);				/* e = (p + 1) / 4 */
	for (k = 31; k >= 0 && carry; k--) {
		t[k]++;
		carry = t[k] == 0;
	}
	for (k = 0; k < 32; k++)
		e[k] = (uint8_t)((t[k] >> 2) | (k ? (t[k - 1] & 3) << 6 : 0));
	memcpy(s, a, sizeof(ec_int));
	ec_fpow(s, e);
	ec_mm(&ec_p, sq, s, s);
	ec_mod_store(b, 32, sq);
	ec_mod_store(c, 32, a);
	for (i = 0; i < 32; i++)
		d |= b[i] ^ c[i];
	memcpy(r, s, sizeof(ec_int));
	return d == 0;
}

/* r = x^3 - 3x + b (mod p) */
void ec_curve_rhs(const uint32_t *x, uint32_t *r)
{
	ec_int t, bb;
	uint8_t a[32];

	ec_init();
	ec_mm(&ec_p, r, x, x);
	ec_mm(&ec_p, r, r, x);			/* x^3 */
	ec_madd(&ec_p, t, x, x);
	ec_madd(&ec_p, t, t, x);		/* 3x */
	ec_msub(&ec_p, r, r, t);
	from_hex(a, B_HEX, 32);
	ec_mod_load(&ec_p, bb, a, 32);
	ec_madd(&ec_p, r, r, bb);
}

/* y^2 == x^3 - 3x + b (mod p) */
int ec_on_curve(const uint8_t pt[EC_POINT])
{
	ec_int x, y, l, r;
	uint8_t a[32], c[32];

	ec_init();
	if (pt[0] != 4 || !br_i31_decode_mod(x, pt + 1, 32, ec_p.m) || !br_i31_decode_mod(y, pt + 33, 32, ec_p.m))
		return 0;
	ec_mm(&ec_p, l, y, y);
	ec_curve_rhs(x, r);
	ec_mod_store(a, 32, l);
	ec_mod_store(c, 32, r);
	return memcmp(a, c, 32) == 0;
}

int ec_from_x(const uint8_t xb[EC_SCALAR], uint8_t pt[EC_POINT])
{
	ec_int x, r, y;

	ec_init();
	if (!br_i31_decode_mod(x, xb, 32, ec_p.m))
		return -1;
	ec_curve_rhs(x, r);
	if (!ec_sqrt(r, y))
		return -1;
	pt[0] = 4;
	memcpy(pt + 1, xb, 32);
	ec_mod_store(pt + 33, 32, y);
	return 0;
}

/* ---- HKDF-SHA256 (RFC 5869) ---- */
void ec_hmac256(const uint8_t *key, size_t klen, const void *const *parts, const size_t *lens, int n, uint8_t out[32])
{
	br_hmac_key_context kc;
	br_hmac_context hc;
	int i;

	br_hmac_key_init(&kc, &br_sha256_vtable, key, klen);
	br_hmac_init(&hc, &kc, 0);
	for (i = 0; i < n; i++)
		br_hmac_update(&hc, parts[i], lens[i]);
	br_hmac_out(&hc, out);
}

void ec_hkdf_extract(const uint8_t *salt, size_t slen, const uint8_t *ikm, size_t ilen, uint8_t prk[32])
{
	const void *p[] = { ikm };
	size_t l[] = { ilen };

	ec_hmac256(salt, slen, p, l, 1, prk);
}

void ec_hkdf_expand(const uint8_t prk[32], const uint8_t *info, size_t ilen, uint8_t *out, size_t olen)
{
	uint8_t t[32];
	size_t pos = 0, tl = 0, n;
	uint8_t ctr = 1;

	while (pos < olen) {
		const void *p[] = { t, info, &ctr };
		size_t l[] = { tl, ilen, 1 };

		ec_hmac256(prk, 32, p, l, 3, t);
		n = olen - pos < 32 ? olen - pos : 32;
		memcpy(out + pos, t, n);
		pos += n;
		tl = 32;
		ctr++;
	}
}
