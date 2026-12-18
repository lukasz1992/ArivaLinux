/*
 * owe.c - OWE key agreement (RFC 8110) on the shared P-256 helpers (ec.c).  The PMK is the
 * HKDF of the ECDH x-coordinate, salted with the x coordinates of both public keys and the group
 * (little-endian, as in the element).  Public keys go on the air as x only (RFC 8110 / RFC 6090
 * compact form).  Written after hostap's owe_build_assoc_req / owe_process_assoc_resp.
 */
#include <string.h>
#include "owe.h"

int owe_ie(uint8_t *ie, const uint8_t pub[EC_POINT])
{
	ie[0] = 255;
	ie[1] = 35;				/* 1 (ext ID) + 2 (group) + 32 (x) */
	ie[2] = 32;				/* OWE Diffie-Hellman Parameter */
	ie[3] = OWE_GROUP;
	ie[4] = 0;
	memcpy(ie + 5, pub + 1, 32);
	return OWE_IE_LEN;
}

const uint8_t *owe_elem(const uint8_t *p, int len)
{
	while (len >= 2 && p[1] + 2 <= len) {
		if (p[0] == 255 && p[1] >= 1 && p[2] == 32)
			return p;
		len -= p[1] + 2;
		p += p[1] + 2;
	}
	return NULL;
}

int owe_find(const uint8_t *p, int len, uint8_t pub[EC_POINT])
{
	p = owe_elem(p, len);
	if (!p || p[1] != 35 || p[3] != OWE_GROUP || p[4] != 0)
		return -1;
	return ec_from_x(p + 5, pub);
}

int owe_pmk(const uint8_t priv[EC_SCALAR], const uint8_t cpub[EC_POINT], const uint8_t apub[EC_POINT],
	    uint8_t pmk[32])
{
	static const uint8_t grp[2] = { OWE_GROUP, 0 };
	static const char info[] = "OWE Key Generation";
	uint8_t x[EC_SCALAR], salt[32 + 32 + 2], prk[32];

	if (ec_ecdh(priv, apub, x))
		return -1;
	memcpy(salt, cpub + 1, 32);
	memcpy(salt + 32, apub + 1, 32);
	memcpy(salt + 64, grp, 2);
	ec_hkdf_extract(salt, sizeof(salt), x, sizeof(x), prk);
	ec_hkdf_expand(prk, (const uint8_t *)info, sizeof(info) - 1, pmk, 32);
	explicit_bzero(x, sizeof(x));
	explicit_bzero(prk, sizeof(prk));
	return 0;
}
