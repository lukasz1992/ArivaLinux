/* ec.h - P-256 helpers for OWE (RFC 8110) and SAE (802.11 12.4): ECDH, modular arithmetic mod p and
 * mod n on BearSSL's i31 integers, and HKDF-SHA256.  Built when OWE=1 or WPA3=1; no I/O. */
#ifndef EC_H
#define EC_H
#include <stddef.h>
#include <stdint.h>

#define EC_SCALAR	32		/* big-endian private scalar / coordinate */
#define EC_POINT	65		/* 0x04 || x || y */

typedef uint32_t ec_int[10];		/* BearSSL i31 integer, 256-bit modulus */

/* P-256 point arithmetic: m31 (30-bit limbs, 32x32->64 multiplies) takes ~35% fewer MIPS32 instructions than m15
 * (measured in qemu-mipsel -cpu 4Kc); both are constant-time */
#define EC_P256	br_ec_p256_m31

/* modular arithmetic context: odd modulus m, its Montgomery constant and R^2 mod m */
struct ec_mod {
	ec_int m, r2;
	uint32_t m0i;
};

extern struct ec_mod ec_p, ec_n;	/* the P-256 field prime p and group order n (ec_init() first) */

void ec_init(void);
/* a random private scalar in [1, n-1] (rnd fills the bytes); 0 on success */
int ec_scalar(uint8_t k[EC_SCALAR], int (*rnd)(uint8_t *, size_t));
/* public point k*G */
int ec_pubkey(const uint8_t k[EC_SCALAR], uint8_t pub[EC_POINT]);
/* x-coordinate of k * peer; -1 if peer is not a point of the curve or the result is the point at infinity */
int ec_ecdh(const uint8_t k[EC_SCALAR], const uint8_t peer[EC_POINT], uint8_t x[EC_SCALAR]);
/* 1 if the 65-byte uncompressed point is on the curve (and its coordinates are below p) */
int ec_on_curve(const uint8_t pt[EC_POINT]);
/* the point (one of the two) with x coordinate x; -1 if there is none */
int ec_from_x(const uint8_t x[EC_SCALAR], uint8_t pt[EC_POINT]);

/* modular arithmetic (inputs below the modulus; results below the modulus) */
void ec_mm(const struct ec_mod *c, uint32_t *d, const uint32_t *a, const uint32_t *b);
void ec_madd(const struct ec_mod *c, uint32_t *d, const uint32_t *a, const uint32_t *b);
void ec_msub(const struct ec_mod *c, uint32_t *d, const uint32_t *a, const uint32_t *b);
/* big-endian bytes (any length) reduced mod c->m into x; and back (len bytes) */
void ec_mod_load(const struct ec_mod *c, uint32_t *x, const uint8_t *b, size_t len);
void ec_mod_store(uint8_t *b, size_t len, const uint32_t *x);
/* 1 if x == 0 */
uint32_t ec_mod_zero(const uint32_t *x);
/* r = x^3 - 3x + b mod p (the curve equation's right-hand side) */
void ec_curve_rhs(const uint32_t *x, uint32_t *r);
/* r = sqrt(a) mod p (a < p, the result is one of the two roots); 1 if a is a square mod p */
uint32_t ec_sqrt(const uint32_t *a, uint32_t *r);
/* x = x^e mod p (e: 32 bytes, big-endian; ordinary integers), windowed and constant-time */
void ec_fpow(uint32_t *x, const uint8_t e[32]);

/* HKDF-SHA256 (RFC 5869) */
void ec_hkdf_extract(const uint8_t *salt, size_t slen, const uint8_t *ikm, size_t ilen, uint8_t prk[32]);
void ec_hkdf_expand(const uint8_t prk[32], const uint8_t *info, size_t ilen, uint8_t *out, size_t olen);
/* HMAC-SHA256 of the concatenation of n parts */
void ec_hmac256(const uint8_t *key, size_t klen, const void *const *parts, const size_t *lens, int n, uint8_t out[32]);
#endif
