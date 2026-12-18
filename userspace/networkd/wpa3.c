/*
 * wpa3.c - SAE (IEEE 802.11-2020 12.4) on the P-256 helpers (ec.c): the password element by
 * hunting-and-pecking (12.4.4.2.2) or hash-to-element (12.4.4.2.3, SSWU of RFC 9380 with z = -10),
 * commit exchange with the anti-clogging token, KCK / PMK / PMKID, confirm.  Group 19 only, no password
 * identifiers on the wire, no rejected-groups element (we offer one group).  The formulas follow
 * hostap's src/common/sae.c and are checked against the Annex J.10 vectors in test_ext.c.
 */
#include <string.h>
#include <bearssl.h>
#include "inner.h"		/* i31 integers, br_ccopy (BearSSL src/inner.h) */
#include "ec.h"
#include "wpa.h"
#include "wpa3.h"

#define EID_EXT		255
#define EID_EXT_TOKEN	93	/* anti-clogging token container (H2E) */

static void max_min(const uint8_t *a, const uint8_t *b, uint8_t out[12])
{
	int hi = memcmp(a, b, 6) > 0;

	memcpy(out, hi ? a : b, 6);
	memcpy(out + 6, hi ? b : a, 6);
}

#define fpow	ec_fpow

/* the 32-byte big-endian p - k (k small) */
static void p_minus(uint8_t out[32], unsigned k)
{
	int i;

	ec_mod_store(out, 32, ec_p.m);
	for (i = 31; k; i--) {
		unsigned v = out[i];

		out[i] = (uint8_t)(v - (k & 0xff));
		k = (k >> 8) + (v < (k & 0xff));
	}
}

static void small(uint32_t *x, uint32_t v)
{
	br_i31_zero(x, ec_p.m[0]);
	x[1] = v;
}

/* ---- hunting-and-pecking ---- */

/* 40 iterations always run; the first square found wins, selected with masks */
int sae_pwe(struct sae *s, const char *pw, const uint8_t mac_s[6], const uint8_t mac_ap[6])
{
	size_t plen = strlen(pw);
	uint8_t addrs[12], prime[32], best[EC_POINT] = { 0 };
	uint32_t found = 0;
	int ctr;

	ec_init();
	max_min(mac_s, mac_ap, addrs);
	ec_mod_store(prime, 32, ec_p.m);
	for (ctr = 1; ctr <= SAE_HUNT_ITER; ctr++) {
		uint8_t c8 = (uint8_t)ctr, seed[32], val[32], yb[32], ynb[32], cand[EC_POINT];
		const void *hp[] = { pw, &c8 };
		size_t hl[] = { plen, 1 };
		ec_int x, rhs, y, yn, z;
		uint32_t ok, qr, take;

		/* pwd-seed = H(MAX(addr) || MIN(addr), password || counter) */
		ec_hmac256(addrs, 12, hp, hl, 2, seed);
		/* pwd-value = KDF-256(pwd-seed, "SAE Hunting and Pecking", p); a candidate if below p */
		wpa_kdf_sha256(seed, 32, "SAE Hunting and Pecking", prime, 32, val, 32);
		ok = br_i31_decode_mod(x, val, 32, ec_p.m);	/* 0 (and x = 0) if val >= p */
		ec_curve_rhs(x, rhs);
		qr = ec_sqrt(rhs, y) & ok;
		br_i31_zero(z, ec_p.m[0]);
		ec_msub(&ec_p, yn, z, y);
		ec_mod_store(yb, 32, y);
		ec_mod_store(ynb, 32, yn);
		br_ccopy((seed[31] ^ yb[31]) & 1, yb, ynb, 32);	/* y's LSB follows the seed's LSB */
		cand[0] = 4;
		memcpy(cand + 1, val, 32);
		memcpy(cand + 33, yb, 32);
		take = qr & ~found & 1;
		br_ccopy(take, best, cand, EC_POINT);
		found |= qr;
		explicit_bzero(seed, sizeof(seed));
		explicit_bzero(val, sizeof(val));
		explicit_bzero(cand, sizeof(cand));
	}
	memcpy(s->pwe, best, EC_POINT);
	explicit_bzero(best, sizeof(best));
	s->h2e = 0;
	return found ? 0 : -1;
}

/* ---- hash-to-element ---- */

/* SSWU (RFC 9380 6.6.2) on P-256, z = -10, a = -3; u < p.  Constant time: both candidates are computed
 * and selected with masks. */
static void sswu(const uint32_t *u, uint8_t pt[EC_POINT])
{
	static ec_int b3, b30;			/* -b/a = b/3 and b/(z*a) = b/30 */
	static int consts;
	uint8_t e[32], yb[32], ynb[32], ub[32];
	ec_int z, u2, t1, t2, m, t, one, x1, x1b, x2, gx1, gx2, y1, y2, yn;
	uint32_t m0, qr;

	if (!consts) {
		ec_int bb, c;

		small(c, 0);
		ec_curve_rhs(c, bb);			/* rhs(0) = b */
		p_minus(e, 2);
		small(c, 3);
		fpow(c, e);
		ec_mm(&ec_p, b3, bb, c);
		small(c, 30);
		fpow(c, e);
		ec_mm(&ec_p, b30, bb, c);
		consts = 1;
	}
	p_minus(e, 10);
	br_i31_decode_mod(z, e, 32, ec_p.m);
	ec_mm(&ec_p, u2, u, u);
	ec_mm(&ec_p, t1, z, u2);			/* z * u^2 */
	ec_mm(&ec_p, t2, t1, t1);
	ec_madd(&ec_p, m, t1, t2);			/* m = z^2 u^4 + z u^2 */
	m0 = ec_mod_zero(m);
	memcpy(t, m, sizeof(t));
	p_minus(e, 2);
	fpow(t, e);					/* t = 1/m (0 if m = 0) */
	small(one, 1);
	ec_madd(&ec_p, t2, one, t);
	ec_mm(&ec_p, x1b, b3, t2);			/* (-b/a)(1 + t) */
	memcpy(x1, x1b, sizeof(x1));
	br_ccopy(m0, x1, b30, sizeof(x1));		/* m = 0: b/(z*a) */
	ec_curve_rhs(x1, gx1);
	ec_mm(&ec_p, x2, t1, x1);			/* x2 = z u^2 x1 */
	ec_curve_rhs(x2, gx2);
	qr = ec_sqrt(gx1, y1);
	ec_sqrt(gx2, y2);
	br_ccopy(qr, x2, x1, sizeof(x2));		/* x = qr ? x1 : x2 */
	br_ccopy(qr, y2, y1, sizeof(y2));		/* y = qr ? y1 : y2 */
	small(t, 0);
	ec_msub(&ec_p, yn, t, y2);
	ec_mod_store(ub, 32, u);
	ec_mod_store(yb, 32, y2);
	ec_mod_store(ynb, 32, yn);
	br_ccopy((ub[31] ^ yb[31]) & 1, yb, ynb, 32);	/* LSB(y) = LSB(u) */
	pt[0] = 4;
	ec_mod_store(pt + 1, 32, x2);
	memcpy(pt + 33, yb, 32);
}

int sae_pt(uint8_t pt[EC_POINT], const uint8_t *ssid, size_t ssid_len, const char *pw, const char *pwid)
{
	static const uint8_t one = 1;
	uint8_t seed[32], val[48], p2[EC_POINT];
	const void *hp[] = { pw, pwid };
	size_t hl[] = { strlen(pw), pwid ? strlen(pwid) : 0 };
	ec_int u;
	int ok;

	ec_init();
	/* pwd-seed = HKDF-Extract(ssid, password [|| identifier]) */
	ec_hmac256(ssid, ssid_len, hp, hl, pwid ? 2 : 1, seed);
	/* u1, u2 = HKDF-Expand(pwd-seed, "SAE Hash to Element u1 P1" / "... u2 P2", 48) mod p */
	ec_hkdf_expand(seed, (const uint8_t *)"SAE Hash to Element u1 P1", 25, val, sizeof(val));
	ec_mod_load(&ec_p, u, val, sizeof(val));
	sswu(u, pt);
	ec_hkdf_expand(seed, (const uint8_t *)"SAE Hash to Element u2 P2", 25, val, sizeof(val));
	ec_mod_load(&ec_p, u, val, sizeof(val));
	sswu(u, p2);
	/* PT = P1 + P2 */
	ok = EC_P256.muladd(pt, p2, EC_POINT, &one, 1, &one, 1, BR_EC_secp256r1);
	explicit_bzero(seed, sizeof(seed));
	explicit_bzero(val, sizeof(val));
	explicit_bzero(p2, sizeof(p2));
	return ok ? 0 : -1;
}

int sae_pwe_h2e(struct sae *s, const uint8_t pt[EC_POINT], const uint8_t mac_s[6], const uint8_t mac_ap[6])
{
	uint8_t addrs[12], zero[32] = { 0 }, val[32], nm1[32];
	const void *hp[] = { addrs };
	size_t hl[] = { 12 };
	uint32_t borrow = 0, ge;
	int i;

	ec_init();
	/* val = H(0^32, MAX(addr) || MIN(addr)) mod (n - 1) + 1; val < 2^256 < 2 (n - 1): one subtraction */
	max_min(mac_s, mac_ap, addrs);
	ec_hmac256(zero, 32, hp, hl, 1, val);
	ec_mod_store(nm1, 32, ec_n.m);
	nm1[31]--;					/* n is odd */
	for (i = 31; i >= 0; i--) {			/* borrow of val - (n - 1): 0 means val >= n - 1 */
		uint32_t d = (uint32_t)val[i] - nm1[i] - borrow;

		borrow = d >> 31;
	}
	ge = borrow ^ 1;
	for (i = 31, borrow = 0; i >= 0; i--) {
		uint32_t d = (uint32_t)val[i] - (nm1[i] & (0 - ge)) - borrow;

		val[i] = (uint8_t)d;
		borrow = d >> 31;
	}
	for (i = 31, borrow = 1; i >= 0; i--) {	/* + 1 */
		uint32_t d = (uint32_t)val[i] + borrow;

		val[i] = (uint8_t)d;
		borrow = d >> 8;
	}
	/* PWE = val * PT */
	memcpy(s->pwe, pt, EC_POINT);
	s->h2e = 1;
	return EC_P256.mul(s->pwe, EC_POINT, val, 32, BR_EC_secp256r1) ? 0 : -1;
}

/* ---- the exchange ---- */

static const uint8_t scalar_one[EC_SCALAR] = { [EC_SCALAR - 1] = 1 };

int sae_commit(struct sae *s, int (*rnd)(uint8_t *, size_t))
{
	uint8_t mask[EC_SCALAR], negm[EC_SCALAR];
	ec_int r, m, t, z, a;
	int ret = 0;

	ec_init();
	if (ec_scalar(s->rnd, rnd) || ec_scalar(mask, rnd))
		return -1;
	ec_mod_load(&ec_n, r, s->rnd, EC_SCALAR);
	ec_mod_load(&ec_n, m, mask, EC_SCALAR);
	ec_madd(&ec_n, t, r, m);			/* commit-scalar = (rand + mask) mod n */
	ec_mod_store(s->scal, EC_SCALAR, t);
	br_i31_zero(z, ec_n.m[0]);
	ec_msub(&ec_n, a, z, m);			/* -mask mod n */
	ec_mod_store(negm, EC_SCALAR, a);
	memcpy(s->elem, s->pwe, EC_POINT);		/* commit-element = -mask * PWE */
	if (ec_mod_zero(t) || !memcmp(s->scal, scalar_one, EC_SCALAR) ||
	    !EC_P256.mul(s->elem, EC_POINT, negm, EC_SCALAR, BR_EC_secp256r1))
		ret = -1;				/* scalar 0 or 1 (2^-255): not allowed, the caller retries */
	explicit_bzero(mask, sizeof(mask));
	explicit_bzero(negm, sizeof(negm));
	explicit_bzero(m, sizeof(m));
	explicit_bzero(a, sizeof(a));
	s->sc = 0;
	return ret;
}

int sae_commit_msg(const struct sae *s, uint8_t *out)
{
	int n = 2;

	out[0] = SAE_GROUP;
	out[1] = 0;
	if (s->token_len && !s->h2e) {			/* H&P: the token right after the group */
		memcpy(out + n, s->token, s->token_len);
		n += s->token_len;
	}
	memcpy(out + n, s->scal, EC_SCALAR);
	memcpy(out + n + EC_SCALAR, s->elem + 1, 64);
	n += EC_SCALAR + 64;
	if (s->token_len && s->h2e) {			/* H2E: in a container element at the end */
		out[n++] = EID_EXT;
		out[n++] = (uint8_t)(s->token_len + 1);
		out[n++] = EID_EXT_TOKEN;
		memcpy(out + n, s->token, s->token_len);
		n += s->token_len;
	}
	return n;
}

int sae_set_token(struct sae *s, const uint8_t *b, size_t len)
{
	if (len < 2 || b[0] != SAE_GROUP || b[1] != 0)
		return -1;
	b += 2;
	len -= 2;
	if (s->h2e) {
		if (len < 3 || b[0] != EID_EXT || b[1] < 1 || (size_t)b[1] + 2 > len || b[2] != EID_EXT_TOKEN)
			return -1;
		len = (size_t)b[1] - 1;
		b += 3;
	}
	if (!len || len > SAE_TOKEN_MAX)
		return -1;
	memcpy(s->token, b, len);
	s->token_len = (uint8_t)len;
	return 0;
}

int sae_peer_commit(struct sae *s, const uint8_t *in, size_t len, const uint8_t mac_s[6], const uint8_t mac_ap[6])
{
	ec_int r, ps, t, sum, sc;
	uint8_t y[EC_SCALAR], k[EC_POINT], keyseed[32], val[32], kp[64], zero[32] = { 0 };
	const void *hp[1];
	size_t hl[1];

	(void)mac_s;
	(void)mac_ap;
	ec_init();
	/* group || scalar || element [|| elements]: an AP does not send a token to the STA */
	if (len < SAE_COMMIT_LEN || in[0] != SAE_GROUP || in[1] != 0)
		return -1;
	memcpy(s->p_scal, in + 2, EC_SCALAR);
	memcpy(s->p_elem + 1, in + 2 + EC_SCALAR, 64);
	s->p_elem[0] = 4;
	/* 1 < scalar < n, element on the curve, and not a reflection of ours */
	if (!br_i31_decode_mod(ps, s->p_scal, EC_SCALAR, ec_n.m) || ec_mod_zero(ps) ||
	    !memcmp(s->p_scal, scalar_one, EC_SCALAR) || !ec_on_curve(s->p_elem))
		return -1;
	if (!memcmp(s->p_scal, s->scal, EC_SCALAR) && !memcmp(s->p_elem, s->elem, EC_POINT))
		return -1;
	/* K = rand * (peer-scalar * PWE + peer-element) = (rand * peer-scalar) * PWE + rand * peer-element */
	ec_mod_load(&ec_n, r, s->rnd, EC_SCALAR);
	ec_mm(&ec_n, t, r, ps);
	ec_mod_store(y, EC_SCALAR, t);
	memcpy(k, s->p_elem, EC_POINT);
	if (!EC_P256.muladd(k, s->pwe, EC_POINT, s->rnd, EC_SCALAR, y, EC_SCALAR, BR_EC_secp256r1)) {
		explicit_bzero(y, sizeof(y));
		return -1;
	}
	/* keyseed = H(0^32, x(K)) (no rejected groups: the salt is all zero for H2E too) */
	hp[0] = k + 1;
	hl[0] = 32;
	ec_hmac256(zero, 32, hp, hl, 1, keyseed);
	/* KCK || PMK = KDF-512(keyseed, "SAE KCK and PMK", (scalar + peer-scalar) mod n); PMKID = its first 16 */
	ec_mod_load(&ec_n, sc, s->scal, EC_SCALAR);
	ec_madd(&ec_n, sum, sc, ps);
	ec_mod_store(val, 32, sum);
	wpa_kdf_sha256(keyseed, 32, "SAE KCK and PMK", val, 32, kp, 64);
	memcpy(s->kck, kp, 32);
	memcpy(s->pmk, kp + 32, 32);
	memcpy(s->pmkid, val, 16);
	explicit_bzero(keyseed, sizeof(keyseed));
	explicit_bzero(kp, sizeof(kp));
	explicit_bzero(k, sizeof(k));
	explicit_bzero(y, sizeof(y));
	explicit_bzero(r, sizeof(r));
	explicit_bzero(t, sizeof(t));
	explicit_bzero(s->rnd, sizeof(s->rnd));		/* not needed after K */
	return 0;
}

void sae_confirm(struct sae *s, uint8_t out[SAE_CONFIRM_LEN])
{
	uint8_t sc[2];
	const void *p[] = { sc, s->scal, s->elem + 1, s->p_scal, s->p_elem + 1 };
	size_t l[] = { 2, EC_SCALAR, 64, EC_SCALAR, 64 };

	s->sc++;
	sc[0] = (uint8_t)s->sc;
	sc[1] = (uint8_t)(s->sc >> 8);
	memcpy(out, sc, 2);
	ec_hmac256(s->kck, 32, p, l, 5, out + 2);
}

int sae_check_confirm(struct sae *s, const uint8_t in[SAE_CONFIRM_LEN])
{
	uint8_t mac[32], d = 0;
	const void *p[] = { in, s->p_scal, s->p_elem + 1, s->scal, s->elem + 1 };
	size_t l[] = { 2, EC_SCALAR, 64, EC_SCALAR, 64 };
	int i;

	ec_hmac256(s->kck, 32, p, l, 5, mac);
	for (i = 0; i < 32; i++)			/* constant time */
		d |= mac[i] ^ in[2 + i];
	explicit_bzero(mac, sizeof(mac));
	return d ? -1 : 0;
}
