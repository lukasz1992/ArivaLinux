/* wpa3.h - SAE (WPA3-Personal, AKM 00-0F-AC:8, group 19 / P-256) as IEEE 802.11-2020 12.4 describes it:
 * the password element by hunting-and-pecking or by hash-to-element (H2E, SSWU), the commit exchange
 * with the anti-clogging token, KCK / PMK / PMKID, confirm.  Checked against the Annex J.10 test vectors
 * (test_ext.c).  Crypto only: the I/O (AUTHENTICATE / ASSOCIATE through nl80211) is in networkd.c.
 * Built with WPA3=1. */
#ifndef WPA3_H
#define WPA3_H
#include <stddef.h>
#include <stdint.h>
#include "ec.h"

#define SAE_GROUP	19
#define SAE_COMMIT_LEN	98		/* group (2, LE) || scalar (32) || element x || y (64): auth body after the status */
#define SAE_CONFIRM_LEN	34		/* send-confirm (2, LE) || confirm (32) */
#define SAE_HUNT_ITER	40		/* hunting-and-pecking iterations, fixed (no early exit) */
#define SAE_TOKEN_MAX	64		/* the longest anti-clogging token we keep */
#define SAE_MSG_MAX	(SAE_COMMIT_LEN + 3 + SAE_TOKEN_MAX)
#define SAE_ST_TOKEN	76		/* status: the AP asks for the anti-clogging token */
#define SAE_ST_H2E	126		/* status of the commits of an H2E exchange */

struct sae {
	uint8_t pwe[EC_POINT];				/* password element */
	uint8_t rnd[EC_SCALAR];				/* our commit randomness (secret) */
	uint8_t scal[EC_SCALAR], elem[EC_POINT];	/* our commit */
	uint8_t p_scal[EC_SCALAR], p_elem[EC_POINT];	/* the AP's commit */
	uint8_t kck[32], pmk[32], pmkid[16];		/* keys from the commit exchange */
	uint16_t sc;					/* our send-confirm counter */
	uint8_t h2e;					/* H2E exchange: status 126, token in a container element */
	uint8_t token_len;
	uint8_t token[SAE_TOKEN_MAX];			/* the anti-clogging token the AP asked for */
};

/* hunting-and-pecking password element for the password and the two MACs (order-independent); 0 on success */
int sae_pwe(struct sae *s, const char *pw, const uint8_t mac_s[6], const uint8_t mac_ap[6]);
/* H2E: PT (0x04 || x || y) of the SSID and password (and password identifier; NULL: none), per network and
 * independent of the MACs; 0 on success */
int sae_pt(uint8_t pt[EC_POINT], const uint8_t *ssid, size_t ssid_len, const char *pw, const char *pwid);
/* H2E: the password element of PT for the two MACs; sets s->h2e; 0 on success */
int sae_pwe_h2e(struct sae *s, const uint8_t pt[EC_POINT], const uint8_t mac_s[6], const uint8_t mac_ap[6]);
/* our commit randomness, scalar and element (after sae_pwe / sae_pwe_h2e); 0 on success */
int sae_commit(struct sae *s, int (*rnd)(uint8_t *, size_t));
/* our commit message, with the anti-clogging token if the AP asked for one (out: SAE_MSG_MAX bytes);
 * returns the length */
int sae_commit_msg(const struct sae *s, uint8_t *out);
/* keeps the anti-clogging token of the AP's status-76 message (body after the status code); 0 on success */
int sae_set_token(struct sae *s, const uint8_t *body, size_t len);
/* the AP's commit (body after the status code): checks it and derives KCK, PMK and PMKID; 0 on success */
int sae_peer_commit(struct sae *s, const uint8_t *in, size_t len, const uint8_t mac_s[6], const uint8_t mac_ap[6]);
/* our confirm message (out: SAE_CONFIRM_LEN bytes) */
void sae_confirm(struct sae *s, uint8_t out[SAE_CONFIRM_LEN]);
/* the AP's confirm message: 0 if it is right */
int sae_check_confirm(struct sae *s, const uint8_t in[SAE_CONFIRM_LEN]);
#endif
