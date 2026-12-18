/* owe.h - OWE (Opportunistic Wireless Encryption, AKM 00-0F-AC:18, group 19 / P-256, RFC 8110).
 * Built with OWE=1.  The DH element rides in (Re)Association Request/Response; no I/O here. */
#ifndef OWE_H
#define OWE_H
#include <stddef.h>
#include <stdint.h>
#include "ec.h"

#define OWE_GROUP	19
#define OWE_IE_LEN	37		/* element ID 255, length 35, ext ID 32, group (2, LE), x (RFC 8110: x only) */

/* the OWE DH Parameter element with our public key (its x coordinate); returns its length */
int owe_ie(uint8_t *ie, const uint8_t pub[EC_POINT]);
/* the first OWE DH Parameter element (ID 255, extension ID 32) among the IEs, any group / length; NULL: none */
const uint8_t *owe_elem(const uint8_t *ies, int len);
/* the AP's DH element among the IEs (0: found and x on the curve; pub: the point with that x) */
int owe_find(const uint8_t *ies, int len, uint8_t pub[EC_POINT]);
/* PMK = HKDF-Expand(HKDF-Extract(x(C) | x(A) | group (LE), x(priv * A)), "OWE Key Generation", 32) */
int owe_pmk(const uint8_t priv[EC_SCALAR], const uint8_t cpub[EC_POINT], const uint8_t apub[EC_POINT],
	    uint8_t pmk[32]);
#endif
