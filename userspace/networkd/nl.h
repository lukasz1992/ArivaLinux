/* nl.h - minimal nl80211 client (generic netlink, no libnl) for a station interface */
#ifndef NL_H
#define NL_H
#include <stdint.h>
#include "wpa.h"

struct nl {
	int fd, ev;		/* request socket, event socket (groups "scan", "mlme") */
	int family;		/* nl80211 generic netlink family id */
	uint32_t seq;
	uint8_t bssid[6];	/* AP of the last CONNECT / ASSOCIATE event */
#if defined(NETWORKD_WPA3) || defined(NETWORKD_OWE)
	uint8_t frame[320]; int frame_len;	/* AUTHENTICATE event: the received management frame */
	/* CONNECT event: the OWE DH element of the AP's (Re)Association Response (only that: the whole IE list of an
	 * 11ac/ax AP is several hundred bytes); 0: none.  37 bytes for group 19. */
	uint8_t owe_dh[40]; int owe_dh_len;
#endif
};

struct bss {
	uint8_t bssid[6];
	uint32_t freq;
	int signal_mbm;
	char ssid[33];
	int privacy, rsn_ok, akm, mfpc, mfpr;
	uint32_t suites;	/* the AKM suites of the RSN IE, bit (1 << type of 00-0F-AC): for the scan label of what we cannot use */
#if defined(NETWORKD_WPA3) || defined(NETWORKD_OWE)
	unsigned akms;		/* AKM suites of the RSN IE, bit (1 << AKM); akm: the PSK one (2 or 6) */
	struct rsn_sum rsn;	/* all suites of the RSN IE, for the check of M3; rsn_ok also tells it is valid */
#endif
#ifdef NETWORKD_WPA3
	int h2e;		/* RSNXE: SAE hash-to-element supported */
#endif
};

enum { NL_EV_NONE, NL_EV_SCAN_DONE, NL_EV_SCAN_ABORTED, NL_EV_CONNECT, NL_EV_DISCONNECT,
       NL_EV_CQM_LOW, NL_EV_CQM_HIGH, NL_EV_BEACON_LOSS
#if defined(NETWORKD_WPA3) || defined(NETWORKD_OWE)
       , NL_EV_AUTH, NL_EV_ASSOC
#endif
};

struct sta {				/* GET_STATION of the AP we are associated with */
	int signal, signal_avg;		/* dBm */
	int tx_rate;			/* 100 kbit/s */
	uint32_t rx_bytes, tx_bytes, connected_time, tx_failed, tx_retries;
};

int nl_open(struct nl *n);
int nl_trigger_scan(struct nl *n, int ifindex, const char *const *ssids, int nssid);
int nl_get_scan(struct nl *n, int ifindex, struct bss *out, int max);
/* bssid NULL: cfg80211's SME picks the AP of the SSID; set: that AP (roaming) */
int nl_connect(struct nl *n, int ifindex, const char *ssid, const uint8_t *bssid, uint32_t freq,
	       const uint8_t *ie, int ie_len, int akm, int mfp);
int nl_disconnect(struct nl *n, int ifindex);
#if defined(NETWORKD_WPA3) || defined(NETWORKD_OWE)
/* SAE without SME (cfg80211 has no SAE in CONNECT in 4.4): AUTHENTICATE with the SAE body
 * (transaction LE16, status LE16, elements) and ASSOCIATE with our RSN IE; replies come as events */
int nl_auth_sae(struct nl *n, int ifindex, const uint8_t *bssid, uint32_t freq, const char *ssid,
		const uint8_t *sae, int sae_len);
int nl_assoc(struct nl *n, int ifindex, const uint8_t *bssid, uint32_t freq, const char *ssid,
	     const uint8_t *ie, int ie_len);
/* DEAUTHENTICATE: ends an authentication in progress (mac80211 drops it and tells the AP); DISCONNECT does
 * nothing there without SME */
int nl_deauth(struct nl *n, int ifindex, const uint8_t *bssid);
#endif
int nl_new_key(struct nl *n, int ifindex, int idx, uint32_t cipher, const uint8_t *key, int klen,
	       const uint8_t *seq, int seqlen, const uint8_t *mac);
int nl_authorize(struct nl *n, int ifindex, const uint8_t *bssid);
int nl_set_cqm(struct nl *n, int ifindex, int thold_dbm, int hyst_db);
int nl_get_station(struct nl *n, int ifindex, const uint8_t *mac, struct sta *s);
/* read one event from n->ev; *status = connect status code / disconnect reason */
int nl_event(struct nl *n, int *status);
#endif
